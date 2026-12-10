package com.example.xquicdemo.xplayer.network

enum class RequestType {
    MPD_FILE,
    VIDEO_INIT,
    VIDEO_CHUNK
}

data class DownloaderRequest(
    val method: String = "GET",
    val url: String,
    val headers: Map<String, String> = emptyMap(),
    val requestType: RequestType,
    val repIndex: Int = -1,
    val videoIndex: Int = -1,
    val chunkIndex: Int = -1
)

data class DownloaderStats(
    val elapsedMs: Long,
    val recvBodySize: Long,
    // ✅ 首字节到达耗时（TTFB），如果没拿到就为 -1
    val firstByteMs: Long = -1L
)
