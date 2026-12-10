package com.example.xquicdemo.xplayer.media

import com.example.xquicdemo.xplayer.nativebridge.NativeMediaRequest

/** Pure mapping kept separate so video/epoch/range propagation is JVM-testable. */
internal object NativeMediaRequestMapper {
    fun map(
        videoIndex: Int,
        renderVisitEpoch: Long,
        uri: String,
        position: Long,
        length: Long,
        key: String?,
        flags: Int,
        requestHeaders: Map<String, String>,
    ): NativeMediaRequest = NativeMediaRequest(
        videoIndex = videoIndex,
        renderVisitEpoch = renderVisitEpoch,
        uri = uri,
        position = position,
        length = length,
        key = key,
        flags = flags,
        requestHeaders = requestHeaders.toMap(),
    )
}
