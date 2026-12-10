package com.example.xquicdemo.xplayer.media

import androidx.media3.datasource.DataSource
import com.example.xquicdemo.xplayer.nativebridge.NativeMediaAccess
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Test

class NativeDataSourceContractTest {
    @Test
    fun propagatesVideoEpochUriAndRangeWithoutMutation() {
        val mutableHeaders = mutableMapOf("Range" to "bytes=40-79")
        val request = NativeMediaRequestMapper.map(
            videoIndex = 4,
            renderVisitEpoch = 19L,
            uri = "https://example.test/v/segment.m4s",
            position = 40L,
            length = 40L,
            key = "segment-4",
            flags = 3,
            requestHeaders = mutableHeaders,
        )
        mutableHeaders.clear()

        assertEquals(4, request.videoIndex)
        assertEquals(19L, request.renderVisitEpoch)
        assertEquals("https://example.test/v/segment.m4s", request.uri)
        assertEquals(40L, request.position)
        assertEquals(40L, request.length)
        assertEquals("bytes=40-79", request.requestHeaders["Range"])
    }

    @Test
    fun factoryContainsOnlyNativeAccessAndVisitIdentityNoHttpFallback() {
        val fieldTypeNames = NativeXquicDataSource.Factory::class.java.declaredFields
            .map { it.type.name }
        assertEquals(1, fieldTypeNames.count { it == NativeMediaAccess::class.java.name })
        assertFalse(fieldTypeNames.any { it.contains("Http", ignoreCase = true) })
        assertFalse(fieldTypeNames.any { it == DataSource.Factory::class.java.name })
    }
}
