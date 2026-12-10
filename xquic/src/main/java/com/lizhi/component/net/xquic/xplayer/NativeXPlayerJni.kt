package com.lizhi.component.net.xquic.xplayer

import com.lizhi.component.net.xquic.quic.XquicLoader

internal object NativeXPlayerJni {
    init {
        XquicLoader.loadLib()
    }

    @JvmStatic
    external fun nativeCreate(
        playbackMode: Int,
        algorithmMode: Int,
        seed: Long,
        reinjection: Int,
        enableSyntheticUserOps: Boolean,
        simulationVideoCount: Int,
        simulationPlayCount: Int,
        mpdUrls: Array<String>,
        baseUrls: Array<String>,
        headerOffsets: IntArray,
        headerNames: Array<String>,
        headerValues: Array<String>,
        switchModelDir: String?,
        cacheDir: String?,
        tracePath: String?,
        gamoraSocketPath: String?,
        gamoraModelPath: String?,
        callback: NativeEventSink,
    ): Long

    @JvmStatic external fun nativeStart(sessionHandle: Long): Int
    @JvmStatic external fun nativeStop(sessionHandle: Long): Int
    @JvmStatic external fun nativeDestroy(sessionHandle: Long): Int

    @JvmStatic
    external fun nativeUpdateNetwork(
        sessionHandle: Long,
        networkType: Int,
        available: Boolean,
        networkHandle: Long,
    ): Int

    @JvmStatic
    external fun nativePlaybackEvent(
        sessionHandle: Long,
        eventType: Int,
        visitEpoch: Long,
        videoIndex: Int,
        monotonicTimeUs: Long,
        mediaPositionUs: Long,
        playbackSpeed: Double,
    ): Int

    /** Returns [readerHandle, resolvedLength, resultCode]. */
    @JvmStatic
    external fun nativeStoreOpen(
        sessionHandle: Long,
        videoIndex: Int,
        visitEpoch: Long,
        uri: String,
        position: Long,
        length: Long,
    ): LongArray

    @JvmStatic
    external fun nativeStoreRead(
        readerHandle: Long,
        destination: ByteArray,
        offset: Int,
        length: Int,
    ): Int

    @JvmStatic external fun nativeStoreClose(readerHandle: Long): Int
}
