package com.lizhi.component.net.xquic.xplayer

import java.io.Closeable

/**
 * Media3-independent, native-only byte source. The app module adapts this to
 * androidx.media3.datasource.DataSource. This class never falls back to HTTP,
 * a file, or another cache when a SegmentStore entry is absent.
 */
class NativeXquicDataSource(
    private val mediaStore: NativeMediaStore,
) : Closeable {
    data class DataSpec(
        val videoIndex: Int,
        val visitEpoch: Long,
        val uri: String,
        val position: Long,
        val length: Long = -1,
    )

    private var reader: NativeMediaStore.Reader? = null
    private var openedUri: String? = null
    private val stateLock = Any()

    /** Returns the resolved length, or -1 while the segment length is unknown. */
    fun open(dataSpec: DataSpec): Long {
        synchronized(stateLock) {
            check(reader == null) { "data source is already open" }
            val result = mediaStore.open(
                videoIndex = dataSpec.videoIndex,
                visitEpoch = dataSpec.visitEpoch,
                uri = dataSpec.uri,
                position = dataSpec.position,
                length = dataSpec.length,
            )
            reader = result.reader
            openedUri = dataSpec.uri
            return result.resolvedLength
        }
    }

    /** Returns a positive byte count or -1 at end of input. */
    fun read(destination: ByteArray, offset: Int, length: Int): Int {
        val current = synchronized(stateLock) {
            checkNotNull(reader) { "data source is not open" }
        }
        return current
            .read(destination, offset, length)
    }

    fun uri(): String? = synchronized(stateLock) { openedUri }

    override fun close() {
        val current = synchronized(stateLock) {
            val value = reader
            reader = null
            openedUri = null
            value
        }
        current?.close()
    }
}
