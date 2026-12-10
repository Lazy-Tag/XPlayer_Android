package com.example.xquicdemo.xplayer.report

import android.content.Context
import com.example.xquicdemo.xplayer.XPlayerLog
import okhttp3.MediaType.Companion.toMediaType
import okhttp3.OkHttpClient
import okhttp3.Request
import okhttp3.RequestBody.Companion.toRequestBody
import org.json.JSONArray
import org.json.JSONObject
import java.io.Closeable
import java.util.UUID
import java.util.concurrent.LinkedBlockingQueue
import java.util.concurrent.TimeUnit
import java.util.concurrent.atomic.AtomicBoolean

/**
 * 一个非常稳健的上报器：
 * - enqueue(report) 异步入队
 * - 单线程常驻发送（失败自动重试 + 指数退避上限）
 * - 服务端不通也不会影响播放线程
 */
class MetricsUploader(
    private val appContext: Context,
    private val baseUrl: String,                 // e.g. "http://metrics.invalid:8444"
    private val logger: XPlayerLog,
    private val tag: String = "MetricsUploader",
) : Closeable {

    private val client = OkHttpClient.Builder()
        .connectTimeout(3, TimeUnit.SECONDS)
        .readTimeout(3, TimeUnit.SECONDS)
        .writeTimeout(3, TimeUnit.SECONDS)
        .retryOnConnectionFailure(true)
        .build()

    private val running = AtomicBoolean(false)
    private var worker: Thread? = null

    private val q = LinkedBlockingQueue<JSONObject>(1024)

    fun start() {
        if (running.getAndSet(true)) return
        worker = Thread {
            loop()
        }.apply {
            name = "MetricsUploader"
            isDaemon = true
            start()
        }
    }

    override fun close() {
        running.set(false)
        try { worker?.interrupt() } catch (_: Throwable) {}
        worker = null
        q.clear()
    }

    fun enqueue(report: JSONObject) {
        // 满了就丢最旧的，避免 OOM
        if (!q.offer(report)) {
            q.poll()
            q.offer(report)
        }
    }

    private fun loop() {
        var backoffMs = 200L
        val maxBackoffMs = 5_000L

        while (running.get()) {
            try {
                val item = q.poll(500, TimeUnit.MILLISECONDS) ?: continue
                val ok = postJson(item)
                if (ok) {
                    backoffMs = 200L
                } else {
                    // 失败：重新入队到队尾 + 退避
                    q.offer(item)
                    Thread.sleep(backoffMs)
                    backoffMs = (backoffMs * 2).coerceAtMost(maxBackoffMs)
                }
            } catch (_: InterruptedException) {
                // exit
            } catch (t: Throwable) {
                logger.e(tag, "uploader loop crash: ${t.message}", t)
                try { Thread.sleep(500) } catch (_: Throwable) {}
            }
        }
    }

    private fun postJson(obj: JSONObject): Boolean {
        return try {
            val url = baseUrl.trimEnd('/') + "/report"
            val body = obj.toString().toRequestBody("application/json; charset=utf-8".toMediaType())
            val req = Request.Builder()
                .url(url)
                .post(body)
                .build()

            client.newCall(req).execute().use { resp ->
                val ok = resp.isSuccessful
                if (!ok) {
                    logger.e(tag, "POST failed code=${resp.code} msg=${resp.message}", null)
                }
                ok
            }
        } catch (t: Throwable) {
            logger.e(tag, "POST exception: ${t.message}", t)
            false
        }
    }

    companion object {
        fun newSessionId(): String = UUID.randomUUID().toString()

        fun jsonArrayOfInt(list: List<Int>): JSONArray {
            val arr = JSONArray()
            for (x in list) arr.put(x)
            return arr
        }
    }
}
