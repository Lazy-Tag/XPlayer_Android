package com.example.xquicdemo.xplayer

import android.content.Context
import android.os.SystemClock
import com.example.xquicdemo.xplayer.nativebridge.AndroidInitialNetworkBootstrap
import com.example.xquicdemo.xplayer.nativebridge.NativeNetworkKind
import com.lizhi.component.net.xquic.quic.AlpnType
import com.lizhi.component.net.xquic.quic.CCType
import com.lizhi.component.net.xquic.quic.CryptoFlag
import com.lizhi.component.net.xquic.quic.FinishFlag
import com.lizhi.component.net.xquic.quic.ProtoVersion
import com.lizhi.component.net.xquic.quic.SendParams
import com.lizhi.component.net.xquic.quic.XquicCallback
import com.lizhi.component.net.xquic.quic.XquicMsgType
import com.lizhi.component.net.xquic.quic.XquicShortNative
import org.json.JSONObject
import java.io.ByteArrayOutputStream
import java.io.IOException
import java.net.URI
import java.util.Locale

data class XPlayerPlaylistVideo(
    val id: String,
    val title: String,
    val mpdPath: String,
    val representations: List<XPlayerPlaylistVideoRepresentation>,
    val sourcePage: String?,
    val license: String?,
    val attribution: String?,
)

data class XPlayerPlaylistVideoRepresentation(
    val id: String,
    val resolution: String,
    val bandwidth: Int,
    val codecs: String,
    val width: Int,
    val height: Int,
)

data class XPlayerPlaylistAudioRepresentation(
    val id: String,
    val bandwidth: Int,
    val codecs: String,
    val sampleRate: Int,
    val channels: Int,
)

data class XPlayerPlaylist(
    val playlistId: String,
    val title: String,
    val formatId: String,
    val durationSec: Int,
    val segmentDurationSec: Int,
    val chunkCount: Int,
    val maxRepresentationCount: Int,
    val audioRepresentation: XPlayerPlaylistAudioRepresentation,
    val mediaBaseUrl: String,
    val videos: List<XPlayerPlaylistVideo>,
) {
    /** Enforced only when the participant explicitly selects the 4K feed. */
    fun requireEveryVideoHasFourK(): XPlayerPlaylist {
        require(videos.all { video ->
            video.representations.any { representation -> representation.resolution == "4k" }
        }) { "the selected 4K source must provide a 4K representation for every video" }
        return this
    }

    fun toVideoSources(headers: Map<String, String>): List<VideoSource> = videos.map { video ->
        val mpdUri = URI(mediaBaseUrl).resolve(video.mpdPath).normalize()
        val path = mpdUri.path.orEmpty()
        val parent = path.substringBeforeLast('/', missingDelimiterValue = "") + "/"
        val baseUri = URI(mpdUri.scheme, mpdUri.authority, parent, null, null)
        VideoSource(
            mpdUrl = mpdUri.toString(),
            baseUrl = baseUri.toString(),
            headers = headers,
            id = video.id,
            title = video.title,
        )
    }

    /** The native reference window plays exactly its first ten logical videos. */
    fun toPlayedVideoSources(headers: Map<String, String>): List<VideoSource> {
        val sources = toVideoSources(headers)
        check(sources.size == XPlayerTypes.PLAY_VIDEO_SIZE_DEFAULT) {
            "validated playlist did not produce ten physical sources"
        }
        check(sources.map(VideoSource::mpdUrl).distinct().size == sources.size) {
            "validated playlist produced duplicate physical MPD URLs"
        }
        return sources
    }
}

enum class XPlayerPlaylistOrigin {
    QUIC,
}

data class LoadedXPlayerPlaylist(
    val playlist: XPlayerPlaylist,
    val origin: XPlayerPlaylistOrigin,
    val quicAttemptDurationMs: Long,
)

/** Strict parser for the remote QUIC feed response. */
object XPlayerPlaylistParser {
    const val FORMAT_ID = "xplayer-avc-aac-segmentbase-2s-variable-ladder-v3"
    const val MAX_VIDEO_REPRESENTATIONS = 6
    private val SAFE_ID = Regex("^[a-z0-9-]{1,64}$")
    private val SAFE_MPD_PATH = Regex("^videos/[a-z0-9-]{1,64}/manifest\\.mpd$")
    private data class ResolutionContract(
        val width: Int,
        val height: Int,
    )
    private val VIDEO_RESOLUTIONS = linkedMapOf(
        "180p" to ResolutionContract(320, 180),
        "360p" to ResolutionContract(640, 360),
        "432p" to ResolutionContract(768, 432),
        "480p" to ResolutionContract(854, 480),
        "540p" to ResolutionContract(960, 540),
        "576p" to ResolutionContract(1024, 576),
        "720p" to ResolutionContract(1280, 720),
        "1080p" to ResolutionContract(1920, 1080),
        "2k" to ResolutionContract(2560, 1440),
        "4k" to ResolutionContract(3840, 2160),
    )
    private val VIDEO_CODECS = setOf(
        "avc1.4D401E",
        "avc1.4D401F",
        "avc1.4D4028",
        "avc1.4D4032",
        "avc1.4D4033",
    )

    fun parse(json: String, feedEndpoint: String): XPlayerPlaylist {
        require(json.toByteArray(Charsets.UTF_8).size <= MAX_PLAYLIST_BYTES) {
            "playlist exceeds $MAX_PLAYLIST_BYTES bytes"
        }
        val root = JSONObject(json)
        require(root.strictInt("schemaVersion") == 1) { "playlist schemaVersion must be 1" }
        val playlistId = root.requiredString("playlistId", 128)
        val title = root.requiredString("title", 200)
        val formatId = root.requiredString("formatId", 96)
        require(formatId == FORMAT_ID) { "unsupported playlist format: $formatId" }
        val durationSec = root.strictInt("durationSec")
        val segmentDurationSec = root.strictInt("segmentDurationSec")
        val chunkCount = root.strictInt("chunkCount")
        require(durationSec == 30 && segmentDurationSec == 2 && chunkCount == 15) {
            "playlist must use 30 seconds, 2-second segments, and 15 chunks"
        }
        val audioJson = root.getJSONObject("audioRepresentation")
        val audioRepresentation = XPlayerPlaylistAudioRepresentation(
            id = audioJson.requiredString("id", 64),
            bandwidth = audioJson.strictInt("bandwidth"),
            codecs = audioJson.requiredString("codecs", 32),
            sampleRate = audioJson.strictInt("sampleRate"),
            channels = audioJson.strictInt("channels"),
        )
        require(audioRepresentation == XPlayerPlaylistAudioRepresentation(
            id = "a0_128k",
            bandwidth = 128_000,
            codecs = "mp4a.40.2",
            sampleRate = 48_000,
            channels = 2,
        )) { "playlist must define the fixed XPlayer AAC representation" }

        val canonicalBase = resolveMediaBaseUrl(
            feedEndpoint,
            root.requiredString("mediaBasePath", 160),
        )
        val videosJson = root.getJSONArray("videos")
        require(videosJson.length() == XPlayerTypes.PLAY_VIDEO_SIZE_DEFAULT) {
            "playlist must contain exactly ${XPlayerTypes.PLAY_VIDEO_SIZE_DEFAULT} videos"
        }
        val knownIds = mutableSetOf<String>()
        val videos = List(videosJson.length()) { index ->
            val value = videosJson.getJSONObject(index)
            val id = value.requiredString("id", 64)
            require(SAFE_ID.matches(id)) { "invalid video id: $id" }
            require(knownIds.add(id)) { "duplicate video id: $id" }
            val mpdPath = value.requiredString("mpdPath", 160)
            require(SAFE_MPD_PATH.matches(mpdPath) &&
                mpdPath == "videos/$id/manifest.mpd"
            ) { "invalid MPD path for $id" }
            val resolved = canonicalBase.resolve(mpdPath).normalize()
            require(nativeAuthority(resolved) == nativeAuthority(canonicalBase) &&
                resolved.path.orEmpty().startsWith(canonicalBase.path.orEmpty())
            ) { "MPD path escapes the configured media origin" }
            val representationsJson = value.getJSONArray("representations")
            require(representationsJson.length() in 1..MAX_VIDEO_REPRESENTATIONS) {
                "$id must define between 1 and $MAX_VIDEO_REPRESENTATIONS video representations"
            }
            val representationIds = mutableSetOf<String>()
            var previousBandwidth = 0
            var previousPixels = 0L
            val representations = List(representationsJson.length()) { repIndex ->
                val rep = representationsJson.getJSONObject(repIndex)
                val repId = rep.requiredString("id", 64)
                require(representationIds.add(repId)) {
                    "$id has duplicate representation id: $repId"
                }
                val resolution = rep.requiredString("resolution", 16)
                val contract = VIDEO_RESOLUTIONS[resolution]
                    ?: throw IllegalArgumentException(
                        "$id/$repId uses unsupported resolution: $resolution",
                    )
                val bandwidth = rep.strictInt("bandwidth")
                val width = rep.strictInt("width")
                val height = rep.strictInt("height")
                val codecs = rep.requiredString("codecs", 32)
                val pixels = width.toLong() * height.toLong()
                require(bandwidth > previousBandwidth && pixels >= previousPixels) {
                    "$id representations must have ascending bandwidth and resolution"
                }
                require(width == contract.width && height == contract.height &&
                    codecs in VIDEO_CODECS
                ) { "$id/$repId does not match the $resolution H.264 contract" }
                previousBandwidth = bandwidth
                previousPixels = pixels
                XPlayerPlaylistVideoRepresentation(
                    id = repId,
                    resolution = resolution,
                    bandwidth = bandwidth,
                    codecs = codecs,
                    width = width,
                    height = height,
                )
            }
            XPlayerPlaylistVideo(
                id = id,
                title = value.requiredString("title", 160),
                mpdPath = mpdPath,
                representations = representations,
                sourcePage = value.optionalString("sourcePage", 512),
                license = value.optionalString("license", 64),
                attribution = value.optionalString("attribution", 240),
            )
        }
        return XPlayerPlaylist(
            playlistId = playlistId,
            title = title,
            formatId = formatId,
            durationSec = durationSec,
            segmentDurationSec = segmentDurationSec,
            chunkCount = chunkCount,
            maxRepresentationCount = videos.maxOf { it.representations.size },
            audioRepresentation = audioRepresentation,
            mediaBaseUrl = canonicalBase.toString(),
            videos = videos,
        )
    }

    private fun resolveMediaBaseUrl(feedEndpoint: String, mediaBasePath: String): URI {
        val feed = URI(feedEndpoint).normalize()
        val scheme = feed.scheme?.lowercase(Locale.US)
        require(scheme == "https" && feed.host != null) {
            "feed endpoint must be an absolute HTTPS URL"
        }
        require(feed.userInfo == null && feed.fragment == null) {
            "feed endpoint must not contain credentials or a fragment"
        }
        require(mediaBasePath.startsWith('/') && mediaBasePath.endsWith('/') &&
            !mediaBasePath.contains("//")
        ) { "mediaBasePath must be an absolute directory path" }
        val pathUri = URI(null, null, mediaBasePath, null).normalize()
        require(pathUri.path == mediaBasePath &&
            pathUri.path.split('/').none { it == "." || it == ".." }
        ) { "mediaBasePath must not contain dot segments" }
        return URI(scheme, feed.authority, mediaBasePath, null, null).normalize()
    }

    private fun nativeAuthority(uri: URI): String {
        val scheme = uri.scheme.lowercase(Locale.US)
        val port = if (uri.port >= 0) uri.port else if (scheme == "https") 443 else 80
        return "$scheme://${uri.host.lowercase(Locale.US)}:$port"
    }

    private fun JSONObject.requiredString(name: String, maxLength: Int): String {
        val value = get(name)
        require(value is String) { "$name must be a string" }
        val trimmed = value.trim()
        require(trimmed.isNotEmpty() && trimmed.length <= maxLength) { "$name is invalid" }
        return trimmed
    }

    private fun JSONObject.optionalString(name: String, maxLength: Int): String? {
        if (!has(name) || isNull(name)) return null
        return requiredString(name, maxLength)
    }

    private fun JSONObject.strictInt(name: String): Int {
        val value = get(name)
        require(value is Number && value !is Double && value !is Float) {
            "$name must be an integer"
        }
        val longValue = value.toLong()
        require(longValue in Int.MIN_VALUE..Int.MAX_VALUE) { "$name is out of range" }
        return longValue.toInt()
    }

    const val MAX_PLAYLIST_BYTES = 256 * 1024
}

internal fun interface PlaylistBodyFetcher {
    @Throws(IOException::class)
    fun fetch(endpoint: String, maxBytes: Int): ByteArray
}

/** One-shot HTTP/3 fetcher used before the long-lived native player exists. */
internal class NativeQuicPlaylistBodyFetcher(context: Context) : PlaylistBodyFetcher {
    private val networkHandles = AndroidInitialNetworkBootstrap.resolve(context)
        .map { candidate ->
            val label = when (candidate.kind) {
                NativeNetworkKind.WIFI -> "Wi-Fi"
                NativeNetworkKind.CELLULAR -> "LTE"
                NativeNetworkKind.OTHER -> error("bootstrap never selects OTHER")
            }
            label to candidate.handle
        }
        .toMutableList()

    override fun fetch(endpoint: String, maxBytes: Int): ByteArray {
        val uri = validateEndpoint(endpoint)
        val output = ByteArrayOutputStream()
        val lock = Any()
        var status: Int? = null
        var finished = false
        var failure: IOException? = null
        var nativeContext = 0L

        val callback = object : XquicCallback {
            override fun callBackData(ret: Int, tag: String?, data: ByteArray, isFinish: Boolean) {
                synchronized(lock) {
                    if (ret != XquicCallback.XQC_OK) {
                        failure = IOException(
                            "playlist QUIC request failed: ret=$ret message=" +
                                data.toString(Charsets.UTF_8).take(160),
                        )
                    } else if (data.isNotEmpty() && failure == null) {
                        val newSize = output.size().toLong() + data.size.toLong()
                        if (newSize > maxBytes.toLong()) {
                            failure = IOException("playlist QUIC response exceeds $maxBytes bytes")
                        } else {
                            output.write(data)
                        }
                    }
                    if (isFinish) finished = true
                }
            }

            override fun callBackMessage(msgType: Int, data: ByteArray) {
                synchronized(lock) {
                    when (msgType) {
                        XquicMsgType.INIT -> nativeContext = data.toString(Charsets.UTF_8)
                            .toLongOrNull() ?: 0L
                        XquicMsgType.HEAD -> status = runCatching {
                            JSONObject(data.toString(Charsets.UTF_8))
                                .optString(":status")
                                .toInt()
                        }.getOrNull()
                        XquicMsgType.DESTROY -> nativeContext = 0L
                    }
                }
            }
        }

        val authority = checkNotNull(uri.rawAuthority ?: uri.host)
        val path = buildString {
            append(uri.rawPath.takeUnless { it.isNullOrEmpty() } ?: "/")
            uri.rawQuery?.let { append('?').append(it) }
        }
        val headers = hashMapOf(
            ":method" to "GET",
            ":scheme" to checkNotNull(uri.scheme),
            ":authority" to authority,
            ":path" to path,
            "accept" to "application/json",
            "x-xplayer-transport" to "quic",
            "x-xplayer-feed" to "1",
        )
        val params = SendParams.Builder()
            .setUrl(endpoint)
            .setConnectTimeOut(QUIC_TIMEOUT_SECONDS)
            .setReadTimeOut(QUIC_TIMEOUT_SECONDS)
            .setMaxRecvLenght(maxBytes)
            .setCCType(CCType.CUBIC)
            .setProtoVersion(ProtoVersion.XQC_VERSION_V1)
            .setAlpnType(AlpnType.ALPN_H3)
            .setCryptoFlag(CryptoFlag.CRYPTO)
            .setFinishFlag(FinishFlag.FINISH)
            .setMpquic(networkHandles.size >= 2)
            .setReinjection(XPlayerTypes.REINJECTION_DEFAULT)
            .setHandlers(networkHandles)
            .setHeaders(headers)
            .build()

        val sendResult = try {
            XquicShortNative().send(params, callback)
        } catch (error: Throwable) {
            throw IOException("playlist QUIC bootstrap could not start", error)
        } finally {
            // The synchronous short client normally destroys itself before
            // returning. If a future implementation returns early, do not
            // leave the native operation alive.
            val context = synchronized(lock) { nativeContext }
            if (context != 0L) runCatching { XquicShortNative().cancel(context) }
        }
        synchronized(lock) {
            failure?.let { throw it }
            if (sendResult != XquicCallback.XQC_OK) {
                throw IOException("playlist QUIC send returned $sendResult")
            }
            if (!finished) throw IOException("playlist QUIC response ended without FIN")
            if (status != 200) throw IOException("playlist QUIC server returned HTTP ${status ?: -1}")
            if (output.size() == 0) throw IOException("playlist QUIC response body is empty")
            return output.toByteArray()
        }
    }

    private fun validateEndpoint(value: String): URI {
        val uri = URI(value).normalize()
        require(uri.scheme.equals("https", ignoreCase = true) && uri.host != null) {
            "playlist QUIC endpoint must be an absolute HTTPS URL"
        }
        require(uri.userInfo == null && uri.fragment == null) {
            "playlist QUIC endpoint must not contain credentials or a fragment"
        }
        return uri
    }

    private companion object {
        const val QUIC_TIMEOUT_SECONDS = 5
    }
}

/**
 * Fetches the real short-video feed over HTTP/3 only. Connection retry is
 * owned by VideoActivity so every attempt rebuilds both the feed request and
 * the native media session with the same algorithm/seed.
 */
class XPlayerPlaylistLoader private constructor(
    private val endpoint: String,
    private val quicFetcher: PlaylistBodyFetcher,
    private val monotonicNowMs: () -> Long,
) {
    constructor(
        context: Context,
        endpoint: String,
    ) : this(
        endpoint = endpoint,
        quicFetcher = NativeQuicPlaylistBodyFetcher(context.applicationContext),
        monotonicNowMs = SystemClock::elapsedRealtime,
    )

    internal constructor(
        endpoint: String,
        quicFetcher: PlaylistBodyFetcher,
        monotonicNowMs: () -> Long,
        @Suppress("UNUSED_PARAMETER") testing: Unit = Unit,
    ) : this(endpoint, quicFetcher, monotonicNowMs)

    @Throws(IOException::class)
    fun load(): LoadedXPlayerPlaylist {
        val startedAtMs = monotonicNowMs()
        val bytes = quicFetcher.fetch(
            endpoint,
            XPlayerPlaylistParser.MAX_PLAYLIST_BYTES,
        )
        return LoadedXPlayerPlaylist(
            playlist = parse(bytes),
            origin = XPlayerPlaylistOrigin.QUIC,
            quicAttemptDurationMs = elapsedSince(startedAtMs),
        )
    }

    private fun parse(bytes: ByteArray): XPlayerPlaylist {
        require(bytes.isNotEmpty()) { "playlist response body is empty" }
        return XPlayerPlaylistParser.parse(bytes.toString(Charsets.UTF_8), endpoint)
    }

    private fun elapsedSince(startedAtMs: Long): Long {
        return (monotonicNowMs() - startedAtMs).coerceAtLeast(0L)
    }
}
