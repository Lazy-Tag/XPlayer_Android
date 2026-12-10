package com.example.xquicdemo.xplayer.media

import android.net.Uri
import androidx.media3.common.C
import androidx.media3.common.PlaybackException
import androidx.media3.common.util.UnstableApi
import androidx.media3.datasource.BaseDataSource
import androidx.media3.datasource.DataSource
import androidx.media3.datasource.DataSourceException
import androidx.media3.datasource.DataSpec
import com.example.xquicdemo.xplayer.nativebridge.NativeMediaAccess
import java.io.IOException
import java.io.InterruptedIOException

/**
 * Media3 data source backed exclusively by the native xquic segment store.
 *
 * This class deliberately has no upstream/default HTTP data source. A missing
 * segment is a playback error so the on-screen rendition cannot silently
 * diverge from the native XPlayer decision trace.
 */
@UnstableApi
class NativeXquicDataSource private constructor(
    private val access: NativeMediaAccess,
    private val videoIndex: Int,
    private val renderVisitEpoch: Long,
) : BaseDataSource(/* isNetwork= */ true) {

    class Factory(
        private val access: NativeMediaAccess,
        private val videoIndex: Int,
        private val renderVisitEpoch: Long,
    ) : DataSource.Factory {
        override fun createDataSource(): DataSource = NativeXquicDataSource(
            access = access,
            videoIndex = videoIndex,
            renderVisitEpoch = renderVisitEpoch,
        )
    }

    private var currentUri: Uri? = null
    private var nativeHandle: Long = 0L
    private var bytesRemaining: Long = C.LENGTH_UNSET.toLong()
    private var opened = false

    override fun getUri(): Uri? = currentUri

    @Throws(IOException::class)
    override fun open(dataSpec: DataSpec): Long {
        check(!opened) { "DataSource is already open" }
        transferInitializing(dataSpec)

        val result = try {
            access.open(
                NativeMediaRequestMapper.map(
                    videoIndex = videoIndex,
                    renderVisitEpoch = renderVisitEpoch,
                    uri = dataSpec.uri.toString(),
                    position = dataSpec.position,
                    length = dataSpec.length,
                    key = dataSpec.key,
                    flags = dataSpec.flags,
                    requestHeaders = dataSpec.httpRequestHeaders,
                )
            )
        } catch (error: IOException) {
            throw DataSourceException(
                "Native xquic media open failed for ${dataSpec.uri}",
                error,
                PlaybackException.ERROR_CODE_IO_UNSPECIFIED,
            )
        } catch (error: RuntimeException) {
            throw DataSourceException(
                "Native xquic media open failed for ${dataSpec.uri}",
                error,
                PlaybackException.ERROR_CODE_IO_UNSPECIFIED,
            )
        }

        nativeHandle = result.handle
        currentUri = dataSpec.uri
        bytesRemaining = when {
            dataSpec.length != C.LENGTH_UNSET.toLong() -> dataSpec.length
            result.resolvedLength >= 0L -> result.resolvedLength
            else -> C.LENGTH_UNSET.toLong()
        }
        opened = true
        transferStarted(dataSpec)
        return bytesRemaining
    }

    @Throws(IOException::class)
    override fun read(target: ByteArray, offset: Int, length: Int): Int {
        if (length == 0) return 0
        check(opened) { "DataSource is not open" }
        if (bytesRemaining == 0L) return C.RESULT_END_OF_INPUT

        val requested = if (bytesRemaining == C.LENGTH_UNSET.toLong()) {
            length
        } else {
            minOf(length.toLong(), bytesRemaining).toInt()
        }

        val count = try {
            access.read(nativeHandle, target, offset, requested)
        } catch (error: IOException) {
            throw DataSourceException(
                "Native xquic media read failed",
                error,
                PlaybackException.ERROR_CODE_IO_UNSPECIFIED,
            )
        } catch (error: RuntimeException) {
            throw DataSourceException(
                "Native xquic media read failed",
                error,
                PlaybackException.ERROR_CODE_IO_UNSPECIFIED,
            )
        }

        if (count < 0) return C.RESULT_END_OF_INPUT
        if (count == 0) {
            // Returning zero for a non-empty read makes Loader spin forever.
            throw InterruptedIOException("Native media read interrupted by state transition")
        }
        if (count > requested) {
            throw DataSourceException(
                "Native media reader returned $count bytes for a $requested-byte request",
                PlaybackException.ERROR_CODE_IO_UNSPECIFIED,
            )
        }

        if (bytesRemaining != C.LENGTH_UNSET.toLong()) bytesRemaining -= count.toLong()
        bytesTransferred(count)
        return count
    }

    override fun close() {
        val handle = nativeHandle
        nativeHandle = 0L
        currentUri = null
        bytesRemaining = C.LENGTH_UNSET.toLong()
        if (handle != 0L) {
            try {
                access.close(handle)
            } finally {
                if (opened) transferEnded()
                opened = false
            }
        } else {
            opened = false
        }
    }
}
