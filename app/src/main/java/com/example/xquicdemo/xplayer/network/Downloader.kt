package com.example.xquicdemo.xplayer.network

import com.example.xquicdemo.deploymentHeaders
import com.example.xquicdemo.xplayer.XPlayerLog
import com.lizhi.component.net.xquic.XquicClient
import com.lizhi.component.net.xquic.listener.XCall
import com.lizhi.component.net.xquic.listener.XCallBack
import com.lizhi.component.net.xquic.mode.XMediaType
import com.lizhi.component.net.xquic.mode.XRequest
import com.lizhi.component.net.xquic.mode.XRequestBody
import com.lizhi.component.net.xquic.mode.XResponse
import java.util.concurrent.atomic.AtomicLong

class Downloader(
    private val xquicClient: XquicClient,
    private val logger: XPlayerLog
) {
    interface Callback {
        // ✅ 把 XCall 传给上层（XPlayer）
        fun onBody(req: DownloaderRequest, data: ByteArray, call: XCall)
        fun onComplete(req: DownloaderRequest, stats: DownloaderStats, error: Throwable?)
    }

    companion object {
        private const val TAG = "Downloader"
        private val TAG_SEQ = AtomicLong(0L)

        // 和 short_conn 对齐：GET 也带 body
        private val EMPTY_JSON_BODY: XRequestBody by lazy {
            XRequestBody.create(
                XMediaType(XMediaType.MEDIA_TYPE_JSON),
                "{}"
            )
        }

        // ✅ 你想带出去的 header key（按服务端约定可改）
        private const val HDR_VIDEO_INDEX = "x-video-index"
        private const val HDR_CHUNK_INDEX = "x-chunk-index"
        private const val HDR_REP_INDEX = "x-rep-index"
        private const val HDR_REQ_TYPE = "x-request-type"
    }

    fun send(req: DownloaderRequest, tag: String, cb: Callback) {
        val startMs = System.currentTimeMillis()
        var firstByteMs = -1L
        var completed = false

        // ✅ 上层“实际收到”的累计字节数（最准）
        var sumBytes = 0L

        // tag 必须唯一
        val uniqTag = "$tag#${TAG_SEQ.incrementAndGet()}@${System.nanoTime()}"

        fun safeByteBody(xResponse: XResponse?): ByteArray {
            if (xResponse == null) return ByteArray(0)
            return try {
                xResponse.xResponseBody.byteBody()
            } catch (_: Throwable) {
                ByteArray(0)
            }
        }

        fun emit(call: XCall, bytes: ByteArray) {
            if (bytes.isEmpty()) return
            if (firstByteMs < 0) firstByteMs = System.currentTimeMillis() - startMs
            sumBytes += bytes.size.toLong()
            cb.onBody(req, bytes, call)
        }

        fun finishOnce(error: Throwable?) {
            if (completed) return
            completed = true

            val now = System.currentTimeMillis()
            val stats = DownloaderStats(
                elapsedMs = now - startMs,
                recvBodySize = sumBytes,
                firstByteMs = if (firstByteMs >= 0) firstByteMs else (now - startMs),
            )
            cb.onComplete(req, stats, error)
        }

        // ============== 构造 headers：把 videoIndex 等写入 header ==============
        val mergedHeaders = LinkedHashMap(deploymentHeaders)

        // 2) 自动注入索引头（只有 >=0 才注入）
        if (req.videoIndex >= 0) mergedHeaders[HDR_VIDEO_INDEX] = req.videoIndex.toString()
        if (req.chunkIndex >= 0) mergedHeaders[HDR_CHUNK_INDEX] = req.chunkIndex.toString()
        if (req.repIndex >= 0) mergedHeaders[HDR_REP_INDEX] = req.repIndex.toString()

        // requestType 也带一下（你服务端/抓包方便）
        mergedHeaders[HDR_REQ_TYPE] = req.requestType.toString()

        // 3) 外部传入 headers 覆盖默认值（Range/tenantId/clientId 等都可覆盖）
        for ((k, v) in req.headers) mergedHeaders[k] = v

        // ============== 构造 Request：对齐 short_conn 行为 ==============
        val builder = XRequest.Builder()
            .url(req.url)
            .get(EMPTY_JSON_BODY)
            .tag(uniqTag)

        for ((k, v) in mergedHeaders) builder.addHeader(k, v)
        val xReq = builder.build()

        logger.i(
            TAG,
            "send: url=${req.url}, tag=$uniqTag, videoIndex=${req.videoIndex}, chunkIndex=${req.chunkIndex}, repIndex=${req.repIndex}, headerNames=${mergedHeaders.keys}"
        )

        xquicClient.newCall(xReq).enqueue(object : XCallBack {
            override fun onFailure(call: XCall, exception: Exception) {
                logger.e(TAG, "onFailure tag=$uniqTag err=${exception.message}", exception)
                // ✅ 失败直接结束
                finishOnce(exception)
            }

            override fun onResponse(call: XCall, xResponse: XResponse, isFinish: Boolean) {
                // ✅ 不管是否 finish，只要有 body 就吐给上层（避免 MPD 只有 fin 回调那次带数据）
                val body = safeByteBody(xResponse)
                if (body.isNotEmpty()) {
                    emit(call, body)
                }

                // ✅ finish 时结束（不在这里额外再吐一次，因为上面已经吐过）
                if (isFinish) {
                    finishOnce(null)
                }
            }
        })
    }
}