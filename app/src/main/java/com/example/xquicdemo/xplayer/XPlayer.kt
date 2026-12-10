// file: app/src/main/java/com/example/xquicdemo/xplayer/XPlayer.kt
package com.example.xquicdemo.xplayer

import Mp4Index
import android.content.Context
import android.os.SystemClock
import com.example.xquicdemo.xplayer.abr.AbrCtx
import com.example.xquicdemo.xplayer.demand.Dashlet
import com.example.xquicdemo.xplayer.network.Downloader
import com.example.xquicdemo.xplayer.network.DownloaderRequest
import com.example.xquicdemo.xplayer.network.DownloaderStats
import com.example.xquicdemo.xplayer.network.RequestQueue
import com.example.xquicdemo.xplayer.network.RequestType
import com.example.xquicdemo.xplayer.parser.Mpd
import com.example.xquicdemo.xplayer.parser.MpdParser
import com.example.xquicdemo.xplayer.parser.MpdRepresentation
import com.example.xquicdemo.xplayer.parser.mp4.Mp4BoxParser
import com.example.xquicdemo.xplayer.parser.mp4.Mp4FragParser
import com.example.xquicdemo.xplayer.report.MetricsUploader
import com.example.xquicdemo.xplayer.smdp.InflightBuilders
import com.example.xquicdemo.xplayer.smdp.SmdpBandwidthAllocator
import com.example.xquicdemo.xplayer.ui.XPlayerUiCallback
import com.example.xquicdemo.xplayer.util.UrlUtil
import com.example.xquicdemo.xplayer.video.Chunk
import com.example.xquicdemo.xplayer.video.FrameInfo
import com.example.xquicdemo.xplayer.video.SwitchModel
import com.example.xquicdemo.xplayer.video.VideoBuffer
import com.example.xquicdemo.xplayer.video.VideoCtx
import com.example.xquicdemo.xplayer.video.VideoState
import com.lizhi.component.net.xquic.XquicClient
import com.lizhi.component.net.xquic.listener.XCall
import org.json.JSONArray
import org.json.JSONObject
import java.util.concurrent.atomic.AtomicBoolean
import java.util.concurrent.atomic.AtomicInteger
import kotlin.math.abs
import kotlin.math.max
import kotlin.math.min
import kotlin.math.roundToInt

class XPlayer(
    private val appContext: Context,
    private val xquicClient: XquicClient,
    private val config: XPlayerConfig,
    private val logger: XPlayerLog,
    private val uiCallback: XPlayerUiCallback? = null,

    // ✅ 只有 AMPHI 传 true，SP/XLINK 传 false
    private val enableSmdpAlloc: Boolean = false,

    // ✅ 新增：上报需要的组名（SP / XLINK / AMPHI）
    private val testGroupName: String = "UNKNOWN",

    // ✅ 新增：上报 server base url，例如 "http://metrics.invalid:8444"
    private val reportServerBaseUrl: String = "http://metrics.invalid:8444",

    private val netCondition: String = "UNKNOWN",   // "NORMAL"/"WEAK"
    private val isWeakNetwork: Boolean = false,     // 服务端聚合更方便
) {
    companion object {
        private const val TAG = "XPlayer"

        private const val DEFAULT_QUEUE_CAP = 10

        private const val REBUF_PEN = 40.0
        private const val SMOOTH_PEN = 1.0

        private const val DASHLET_MU = REBUF_PEN
        private const val DASHLET_F = 25.0
        private const val DASHLET_DT = 0.05
        private const val DASHLET_MAX_CAND = 12
        private const val DASHLET_MAX_GRID = 512

        private const val TICK_MS = 10L

        private const val DEFAULT_TOTAL_BPS_FALLBACK = 5_000_000.0 // 5 Mbps
        private const val ALLOC_TICK_MS = 100L
        private const val ALLOC_HORIZON = 3
    }

    // ✅ 上报 session
    private var sessionId: String = MetricsUploader.newSessionId()
    private var uploader: MetricsUploader? = null
    private val sessionStartMs: Long = System.currentTimeMillis()

    // ✅ 新增：把 QoE 组成项细节也缓存下来，供 UI / 最终上报使用
    @Volatile private var avgBitrateWinLatestMbps: Double = 0.0
    @Volatile private var smoothSumWinLatestMbps: Double = 0.0
    @Volatile private var recvBytesWinLatest: Long = 0L
    @Volatile private var wasteBytesWinLatest: Long = 0L

    // ✅ 只播放/统计前 playWindow 个视频（QoE 窗口）
    private val playWindow: Int = max(0, config.videoSize - 5)

    // ✅ 新增：下载窗口（demand/allocator/下载不再受 playWindow 限制）
    private val downloadWindow: Int = max(0, config.videoSize)

    private val videos: Array<VideoCtx?> = arrayOfNulls(config.videoSize)
    private val abr: AbrCtx = AbrCtx()
    private var mpd: Mpd? = null

    private val mpdBuffer = VideoBuffer()
    private val downloader = Downloader(xquicClient, logger)
    private val requestQueue = RequestQueue(DEFAULT_QUEUE_CAP)

    private val demand = Dashlet(
        mu = DASHLET_MU,
        horizonF = DASHLET_F,
        dt = DASHLET_DT,
        maxGrid = DASHLET_MAX_GRID,
        maxCand = DASHLET_MAX_CAND
    )

    private var inflightChunks = 0
    private var maxInflight = 1

    @Volatile private var currIndex = 0

    @Volatile private var playedTimeSecWin = 0.0
    @Volatile private var rebufferingTimeMsWin = 0L
    @Volatile private var startTimeMsWin = 0L

    @Volatile private var consumeSizeBytesWin = 0L

    @Volatile private var recvSizeBytesAll = 0L
    @Volatile private var consumeSizeBytesAll = 0L

    @Volatile private var qoeWinLatest: Double = 0.0
    @Volatile private var wasteRateWinLatest: Double = 0.0

    @Volatile private var chunkDurationS = config.chunkDurationSec

    @Volatile private var downloadingVideo = -1
    @Volatile private var downloadingChunk = -1
    @Volatile private var downloadingRep = -1

    private val running = AtomicBoolean(false)
    private val stopSending = AtomicBoolean(false)
    private var consumerThread: Thread? = null

    // ✅ 吞吐探测更新阈值
    private val TP_UPDATE_MIN_MS = 500L
    @Volatile private var lastTpUpdateMs: Long = 0L

    // ✅ alloc/updateQoE 推送阈值
    private val PROBE_UPDATE_MIN_MS = 1000L
    @Volatile private var lastProbePushMs: Long = 0L

    // ✅ 新增：QoE 窗口结束标记（consumer 到 playWindow 就结束，但下载继续）
    private val qoeWindowFinished = AtomicBoolean(false)

    private fun shouldPushProbeNow(): Boolean {
        val now = SystemClock.elapsedRealtime()
        return if (now - lastProbePushMs >= PROBE_UPDATE_MIN_MS) {
            lastProbePushMs = now
            true
        } else false
    }

    // ===================== ✅ “只最终上报一次”开关 =====================
    private val finalReported = AtomicBoolean(false)

    // ===================== XCall 透传到 XPlayer =====================
    @Volatile private var lastOnBodyCall: XCall? = null
    private val callLock = Any()
    private val callMap = HashMap<Long, XCall>()

    private fun putCallForChunk(key: Long, call: XCall) {
        lastOnBodyCall = call
        synchronized(callLock) { callMap[key] = call }
    }
    private fun removeCallForChunk(key: Long) { synchronized(callLock) { callMap.remove(key) } }

    private fun pickAnyActiveCall(): XCall? {
        val c1 = lastOnBodyCall
        if (c1 != null) return c1
        synchronized(callLock) { return callMap.values.firstOrNull() }
    }

    private fun pushAllocByCallUpdateQoE(streamSize: Int, videoIndex: IntArray, weights: IntArray) {
        val call = pickAnyActiveCall() ?: return
        val n = min(streamSize, min(videoIndex.size, weights.size))
        if (n <= 0) return
        val vids = if (videoIndex.size == n) videoIndex else videoIndex.copyOfRange(0, n)
        val ws = if (weights.size == n) weights else weights.copyOfRange(0, n)
        call.updateQoE(n, vids, ws)
    }

    // ===================== SMDP Bandwidth Allocator =====================
    @Volatile private var lastThroughputBps: Double = 0.0
    @Volatile private var allocRatiosPermille: IntArray = IntArray(config.videoSize)
    fun getAllocRatiosPermille(): IntArray = allocRatiosPermille

    private data class InflightInfo(
        val videoIndex: Int,
        val chunkIndex: Int,
        var repIndex: Int,
        var durationSec: Double,
        var requestSizeBytes: Long,
        var recvBytes: Long
    )

    private val inflightLock = Any()
    private val inflightMap = LinkedHashMap<Long, InflightInfo>()

    private fun inflightKey(vid: Int, chk: Int): Long {
        return (vid.toLong() shl 32) or (chk.toLong() and 0xffffffffL)
    }
    private fun decodeChk(key: Long): Int = (key and 0xffffffffL).toInt()

    private var smdpAllocator: SmdpBandwidthAllocator? = null

    private val allocRunning = AtomicBoolean(false)
    private var allocThread: Thread? = null

    private fun startAllocLoop() {
        if (allocRunning.getAndSet(true)) return
        allocThread = Thread {
            try {
                if (enableSmdpAlloc) smdpAllocLoop() else simpleAllocLoop()
            } catch (t: Throwable) {
                logger.e(TAG, "allocLoop crashed: ${t.message}", t)
            }
        }.apply {
            name = if (enableSmdpAlloc) "XPlayerAllocLoopSMDP" else "XPlayerAllocLoopSimple"
            isDaemon = true
            start()
        }
    }

    private fun stopAllocLoop() {
        allocRunning.set(false)
        try { allocThread?.interrupt() } catch (_: Throwable) {}
        allocThread = null
    }

    /**
     * 从 currIndex 开始挑 K 个 video（默认 2）用于 updateQoE / 轻量探测。
     * ✅ 改动：不再被 playWindow 限制，最多到 downloadWindow
     */
    private fun pickVidsForReportFromCurrent(k: Int = 2): IntArray {
        val picked = LinkedHashSet<Int>(k)

        val start = currIndex.coerceIn(0, max(0, videos.size - 1))
        val endExclusive = min(videos.size, downloadWindow) // ✅ 不再 min(..., playWindow)

        var i = start
        while (i < endExclusive && picked.size < k) {
            picked.add(i)
            i++
        }

        if (picked.size < k) {
            synchronized(inflightLock) {
                for ((_, info) in inflightMap) {
                    if (info.videoIndex >= currIndex && info.videoIndex < endExclusive) {
                        picked.add(info.videoIndex)
                        if (picked.size >= k) break
                    }
                }
            }
        }

        if (picked.size < k) {
            val n = requestQueue.getSize()
            for (idx in 0 until n) {
                val st = requestQueue.peekAt(idx) ?: continue
                if (st.videoIndex >= currIndex && st.videoIndex < endExclusive) {
                    picked.add(st.videoIndex)
                    if (picked.size >= k) break
                }
            }
        }

        val arr = picked.toIntArray()
        return if (arr.size > k) arr.copyOfRange(0, k) else arr
    }

    /**
     * ✅ 强制：对已经播放/切走的视频（vid < currIndex）分配比例为 0
     * ✅ 改动：不再对 i >= playWindow 清零（allocator 不考虑 playWindow）
     */
    private fun clampRatiosFromCurrIndex(ratiosPermille: IntArray): IntArray {
        val out = ratiosPermille.copyOf()
        for (i in out.indices) {
            if (i < currIndex) out[i] = 0
            if (out[i] < 0) out[i] = 0
        }
        return out
    }

    // ===================== ✅ 切换时取消 inflight =====================

    private fun safeCancelCall(call: XCall) {
        try {
            val cls = call::class.java
            val m = cls.methods.firstOrNull { it.name == "cancel" && it.parameterTypes.isEmpty() }
                ?: cls.methods.firstOrNull { it.name == "close" && it.parameterTypes.isEmpty() }
                ?: cls.methods.firstOrNull { it.name == "abort" && it.parameterTypes.isEmpty() }
                ?: cls.methods.firstOrNull { it.name == "release" && it.parameterTypes.isEmpty() }
            m?.invoke(call)
        } catch (_: Throwable) {}
    }

    private fun cancelInflightForVideo(vid: Int) {
        val keysToCancel = ArrayList<Long>()

        synchronized(inflightLock) {
            for ((k, info) in inflightMap) {
                if (info.videoIndex == vid) keysToCancel.add(k)
            }
        }
        if (keysToCancel.isEmpty()) return

        synchronized(callLock) {
            for (k in keysToCancel) {
                val c = callMap[k]
                if (c != null) safeCancelCall(c)
            }
        }

        synchronized(inflightLock) {
            for (k in keysToCancel) inflightMap.remove(k)
        }
        synchronized(callLock) {
            for (k in keysToCancel) callMap.remove(k)
        }

        inflightChunks = max(0, inflightChunks - keysToCancel.size)

        val v = videos.getOrNull(vid)
        if (v != null) {
            for (k in keysToCancel) {
                val chk = decodeChk(k)
                val ck = v.chunks?.getOrNull(chk)
                if (ck != null) {
                    ck.failed = true
                    ck.done = false
                    try { ck.data.release() } catch (_: Throwable) {}
                }
            }
            v.state = VideoState.PAUSING
        }

        if (downloadingVideo == vid) {
            downloadingVideo = -1
            downloadingChunk = -1
            downloadingRep = -1
        }
    }

    // ===================== alloc loop =====================

    private fun simpleAllocLoop() {
        while (allocRunning.get()) {
            try {
                val vids = pickVidsForReportFromCurrent(k = 2)
                if (vids.isEmpty()) {
                    Thread.sleep(ALLOC_TICK_MS)
                    continue
                }

                val out = IntArray(videos.size)
                val v0 = currIndex
                if (v0 in out.indices) out[v0] = 1000 // ✅ 不再要求 v0 < playWindow
                allocRatiosPermille = clampRatiosFromCurrIndex(out)

                if (shouldPushProbeNow()) {
                    val weights = IntArray(vids.size) { idx ->
                        val vid = vids[idx]
                        if (vid == currIndex) 1000 else 0
                    }
                    pushAllocByCallUpdateQoE(vids.size, vids, weights)
                }
            } catch (e: Throwable) {
                logger.e(TAG, "simpleAllocLoop failed: ${e.message}", e)
            }
            try { Thread.sleep(ALLOC_TICK_MS) } catch (_: InterruptedException) {}
        }
    }

    private fun smdpAllocLoop() {
        while (allocRunning.get()) {
            val alloc = smdpAllocator
            if (alloc != null) {
                val totalBps = estimateTotalBpsForAlloc()
                try {
                    val res = alloc.allocate(totalBps, horizon = ALLOC_HORIZON)
                    val ratios = res.ratios
                    val outRaw = IntArray(videos.size) { i ->
                        val r = if (i in ratios.indices) ratios[i] else 0.0
                        (r * 1000.0).roundToInt().coerceAtLeast(0)
                    }

                    val out = clampRatiosFromCurrIndex(outRaw) // ✅ 不再清零 i>=playWindow
                    allocRatiosPermille = out

                    if (shouldPushProbeNow()) {
                        val vids = pickVidsForReportFromCurrent(k = 2)
                        val weights = IntArray(vids.size) { idx ->
                            val vid = vids[idx]
                            if (vid in out.indices) out[vid] else 0
                        }
                        pushAllocByCallUpdateQoE(vids.size, vids, weights)
                    }
                } catch (e: Throwable) {
                    logger.e(TAG, "smdpAllocLoop allocate failed: ${e.message}", e)
                }
            }
            try { Thread.sleep(ALLOC_TICK_MS) } catch (_: InterruptedException) {}
        }
    }

    // ===================== allocator init =====================

    private fun maybeInitAllocator() {
        if (allocRunning.get()) return
        if (enableSmdpAlloc && smdpAllocator == null) {
            smdpAllocator = SmdpBandwidthAllocator(
                videoSize = videos.size,
                nowPlayingIndexProvider = { currIndex },
                videoCtxProvider = { i -> videos.getOrNull(i) },

                // ✅ 改动：不再过滤 st.videoIndex >= playWindow
                requestQueueSnapshotProvider = {
                    val out = ArrayList<SmdpBandwidthAllocator.RequestState>()
                    val n = requestQueue.getSize()
                    for (k in 0 until n) {
                        val st = requestQueue.peekAt(k) ?: continue
                        if (st.videoIndex < currIndex) continue
                        out.add(
                            SmdpBandwidthAllocator.RequestState(
                                videoIndex = st.videoIndex,
                                chunkIndex = st.chunkIndex,
                                durationSec = chunkDurationS
                            )
                        )
                    }
                    out
                },

                // ✅ 改动：不再过滤 info.videoIndex >= playWindow
                inflightProvider = {
                    val ladder = abrLadderKbpsArray()
                    val list = ArrayList<SmdpBandwidthAllocator.InflightTask>(2)
                    synchronized(inflightLock) {
                        for ((_, info) in inflightMap) {
                            if (info.videoIndex < currIndex) continue
                            if (list.size >= 2) break
                            list.add(
                                InflightBuilders.fromProgress(
                                    videoIndex = info.videoIndex,
                                    chunkIndex = info.chunkIndex,
                                    repIndex = info.repIndex,
                                    requestSizeBytes = info.requestSizeBytes,
                                    recvBytes = info.recvBytes,
                                    chunkDurationSec = info.durationSec,
                                    abrLadderKbps = ladder
                                )
                            )
                        }
                    }
                    list
                },

                abrLadderKbpsProvider = { abrLadderKbpsArray() },
                chunkDurationSecProvider = { chunkDurationS },
                switchModelProvider = { i -> videos.getOrNull(i)?.switchModel },
                rebufPenalty = REBUF_PEN,
                smoothPenalty = SMOOTH_PEN
            )
        }
        startAllocLoop()
    }

    private fun abrLadderKbpsArray(): IntArray {
        val n = max(0, abr.bitrateNums)
        val out = IntArray(n)
        for (i in 0 until n) out[i] = abr.bitrates[i]
        return out
    }

    private fun abrEstimatedBpsOrNull(): Double? {
        return try {
            val m = abr::class.java.methods.firstOrNull {
                it.parameterTypes.isEmpty() &&
                        (it.name.equals("getThroughputBps", true) ||
                                it.name.equals("getTpBps", true) ||
                                it.name.equals("getBandwidthBps", true) ||
                                it.name.equals("getBwBps", true))
            }
            if (m != null) {
                val v = (m.invoke(abr) as? Number)?.toDouble()
                if (v != null && v.isFinite() && v > 0.0) return v
            }
            val f = abr::class.java.fields.firstOrNull {
                it.name.equals("throughputBps", true) ||
                        it.name.equals("tpBps", true) ||
                        it.name.equals("bandwidthBps", true) ||
                        it.name.equals("bwBps", true)
            }
            val v2 = (f?.get(abr) as? Number)?.toDouble()
            if (v2 != null && v2.isFinite() && v2 > 0.0) v2 else null
        } catch (_: Throwable) { null }
    }

    private fun estimateTotalBpsForAlloc(): Double {
        val abrBps = abrEstimatedBpsOrNull()
        if (abrBps != null) return abrBps
        if (lastThroughputBps.isFinite() && lastThroughputBps > 0.0) return lastThroughputBps
        return DEFAULT_TOTAL_BPS_FALLBACK
    }

    // ===================== lifecycle =====================

    fun startInit() {
        sessionId = MetricsUploader.newSessionId()
        finalReported.set(false)
        qoeWindowFinished.set(false)

        uploader?.close()
        uploader = MetricsUploader(appContext, reportServerBaseUrl, logger).also { it.start() }

        initVideos()
        requestQueue.init(DEFAULT_QUEUE_CAP)

        maxInflight = max(1, config.maxInflight)
        inflightChunks = 0

        currIndex = 0
        playedTimeSecWin = 0.0
        rebufferingTimeMsWin = 0L
        startTimeMsWin = 0L
        consumeSizeBytesWin = 0L

        recvSizeBytesAll = 0L
        consumeSizeBytesAll = 0L

        qoeWinLatest = 0.0
        wasteRateWinLatest = 0.0

        chunkDurationS = config.chunkDurationSec
        stopSending.set(false)

        downloadingVideo = -1
        downloadingChunk = -1
        downloadingRep = -1

        synchronized(inflightLock) { inflightMap.clear() }
        smdpAllocator = null
        lastThroughputBps = 0.0

        lastTpUpdateMs = 0L
        lastProbePushMs = 0L

        stopAllocLoop()
        allocRatiosPermille = IntArray(config.videoSize)

        synchronized(callLock) { callMap.clear() }
        lastOnBodyCall = null

        fetchMpdThenVideoInit()
        notifyDownloadUi()
    }

    fun close() {
        stopAll()
        requestQueue.destroy()
        for (i in videos.indices) videos[i] = null
        try { uploader?.close() } catch (_: Throwable) {}
        uploader = null
    }

    private fun stopAll() {
        stopSending.set(true)
        stopConsumer()
        stopAllocLoop()
    }

    fun updateChunkDurationSec(durSec: Double) {
        if (durSec > 1e-6) chunkDurationS = durSec
    }

    private fun initVideos() {
        for (i in videos.indices) {
            val v = VideoCtx()
            v.consumedIndex = -1
            v.transIndex = 0
            v.lastRepIndex = -1
            v.state = VideoState.PAUSING
            v.wallTs = 0.0
            v.playedTime = 0.0
            v.bufferedTime = 0.0
            v.recvSize = 0L
            videos[i] = v
        }
    }

    // ===================== MPD fetch + parse =====================

    private fun fetchMpdThenVideoInit() {
        mpdBuffer.reset()
        val mpdReq = DownloaderRequest(
            method = "GET",
            url = config.mpdUrl,
            headers = mapOf(
                "tenantId" to config.tenantId,
                "clientId" to config.clientId
            ),
            requestType = RequestType.MPD_FILE,
            videoIndex = -1,
            chunkIndex = -1,
            repIndex = -1
        )
        downloader.send(mpdReq, tag = "mpd", cb = object : Downloader.Callback {
            override fun onBody(req: DownloaderRequest, data: ByteArray, call: XCall) {
                lastOnBodyCall = call
                mpdBuffer.write(data, 0, data.size)
            }
            override fun onComplete(req: DownloaderRequest, stats: DownloaderStats, error: Throwable?) {
                if (error != null) {
                    logger.e(TAG, "MPD_FILE failed: ${error.message}", error)
                    return
                }
                val parsed = MpdParser.parse(mpdBuffer.toByteArray())
                if (parsed == null) {
                    logger.e(TAG, "Parse MPD failed", null)
                    return
                }
                mpd = parsed
                val aset = parsed.periods.getOrNull(0)?.adaptationSets?.getOrNull(0)
                if (aset == null) {
                    logger.e(TAG, "MPD missing Period[0]/AdaptationSet[0]", null)
                    return
                }
                abr.bitrateNums = 0
                for (i in aset.representations.indices) {
                    val rep = aset.representations[i]
                    abr.bitrates[i] = (rep.bandwidth / 1000L).toInt()
                    abr.bitrateNums++
                }
                doVideoInitAllReps(parsed)
            }
        })
    }

    // ===================== VIDEO_INIT each rep =====================

    private fun doVideoInitAllReps(parsed: Mpd) {
        val aset = parsed.periods[0].adaptationSets[0]
        val repCount = aset.representations.size
        val done = AtomicInteger(0)
        val repInitBuffers = Array(repCount) { VideoBuffer() }

        for (i in 0 until repCount) {
            val rep = aset.representations[i]
            val (initS, initE) = parseRange(rep.initChunk.trim())
                ?: run { logger.e(TAG, "Rep[$i] bad init range: ${rep.initChunk}", null); return }
            val (idxS, idxE) = parseRange(rep.indexChunk.trim())
                ?: run { logger.e(TAG, "Rep[$i] bad index range: ${rep.indexChunk}", null); return }

            val rangeHeader = "bytes=$initS-$idxE"
            val fileUrl = UrlUtil.joinBase(config.baseUrl, rep.baseUrl)
            repInitBuffers[i].reset()

            val req = DownloaderRequest(
                method = "GET",
                url = fileUrl,
                headers = mapOf(
                    "range" to rangeHeader,
                    "tenantId" to config.tenantId,
                    "clientId" to config.clientId
                ),
                requestType = RequestType.VIDEO_INIT,
                repIndex = i,
                videoIndex = 0
            )

            downloader.send(req, tag = "video_init", cb = object : Downloader.Callback {
                override fun onBody(req: DownloaderRequest, data: ByteArray, call: XCall) {
                    lastOnBodyCall = call
                    repInitBuffers[i].write(data, 0, data.size)
                }
                override fun onComplete(req: DownloaderRequest, stats: DownloaderStats, error: Throwable?) {
                    if (error == null) {
                        val bytes = repInitBuffers[i].toByteArray()
                        rep.initIndexBytes = bytes
                        val ok = parseMetaForRep(rep, initS, initE, idxS, idxE)
                        if (!ok) logger.e(TAG, "parseMetaForRep failed rep[$i]", null)
                    } else {
                        logger.e(TAG, "VIDEO_INIT rep[$i] failed: ${error.message}", error)
                    }

                    if (done.incrementAndGet() >= repCount) {
                        val okAll = initAllVideosAfterMeta(parsed)
                        if (!okAll) {
                            logger.e(TAG, "initAllVideosAfterMeta failed", null)
                            return
                        }
                        initSwitchModelsAfterMeta()
                        maybeInitAllocator()

                        val chunkCount = videos.getOrNull(0)?.chunkCount ?: 0
                        uiCallback?.onMetaReady(videos.size, chunkCount, chunkDurationS)

                        inflightChunks = 0
                        while (inflightChunks < maxInflight) {
                            val sent = sendNextChunk()
                            if (!sent) break
                            inflightChunks++
                        }
                        notifyDownloadUi()
                        startConsumer()
                    }
                }
            })
        }
    }

    private fun parseMetaForRep(rep: MpdRepresentation, initS: Long, initE: Long, idxS: Long, idxE: Long): Boolean {
        val bytes = rep.initIndexBytes ?: return false
        val initSize = (initE - initS + 1).toInt()
        if (initSize <= 0 || initSize > bytes.size) return false
        val indexSize = (idxE - idxS + 1).toInt()
        if (indexSize <= 0) return false
        val expectTotal = initSize + indexSize
        if (expectTotal > bytes.size + 8) return false

        val parsed = Mp4BoxParser.parseInit(bytes, len = bytes.size) ?: return false
        val roots = parsed.first
        val moov = roots.firstOrNull { it.type == "moov" } ?: return false
        rep.mp4Roots = roots
        rep.moov = moov
        rep.moovBytes = bytes

        val indexOff = initSize
        val indexEndExclusive = min(bytes.size, initSize + indexSize)
        val (sidxOff, sidxBoxSize) = Mp4Index.findSidx(bytes, indexOff, indexEndExclusive) ?: return false
        val absFileBase = initS
        val sidxAvail = min(bytes.size - sidxOff, sidxBoxSize)
        val ranges = Mp4Index.buildRanges(absFileBase = absFileBase, buf = bytes, sidxOff = sidxOff, sidxAvail = sidxAvail)
            ?: return false
        rep.ranges = ranges
        return true
    }

    private fun initAllVideosAfterMeta(parsed: Mpd): Boolean {
        val aset = parsed.periods[0].adaptationSets[0]
        if (aset.representations.isEmpty()) return false
        val chunkCount = aset.representations[0].ranges.size
        if (chunkCount <= 0) return false
        for (i in aset.representations.indices) {
            if (aset.representations[i].ranges.size != chunkCount) return false
        }
        for (i in videos.indices) {
            val v = videos[i] ?: continue
            v.transIndex = 0
            v.lastRepIndex = -1
            v.chunkCount = chunkCount
            v.chunks = arrayOfNulls(chunkCount)
            v.bitrates = IntArray(chunkCount) { 0 }
            v.bufferedTime = 0.0
            v.playedTime = 0.0
            v.recvSize = 0L
            v.state = VideoState.PAUSING
            v.wallTs = 0.0
            v.consumedIndex = -1
        }
        return true
    }

    private fun initSwitchModelsAfterMeta() {
        var seed = config.randSeed
        for (i in videos.indices) {
            val v = videos[i] ?: continue
            val sm = SwitchModel(ctx = appContext, seed = seed, dirName = config.switchModelsDirName)
            sm.loadAndSample()
            v.switchModel = sm
            seed *= 2
        }
    }

    // ===================== Demand =====================

    private fun rebuildDemandQueue() {
        requestQueue.clear()
        val view = XPlayerRuntimeView.from(videos, currIndex, chunkDurationS)
        demand.rebuildRequestQueue(view, requestQueue)
    }

    private fun moveFirstSendableToHead() {
        val n = requestQueue.getSize()
        for (i in 0 until n) {
            val st = requestQueue.peekAt(i) ?: continue
            val v = videos.getOrNull(st.videoIndex) ?: continue

            // ✅ 改动：不再要求 st.videoIndex < playWindow
            if (v.state == VideoState.PAUSING && st.videoIndex >= currIndex) {
                requestQueue.swapHeadWith(i)
                break
            }
        }
    }

    private fun selectRepByAbr(vid: Int, chk: Int, repCount: Int): Int {
        val L = min(requestQueue.getSize(), abr.horizonDefault)
        if (L <= 0) return 0
        val choice = abr.selectRepForChunk(
            videos = videos,
            currIndex = currIndex,
            requestQueue = requestQueue,
            chunkDurationS = chunkDurationS,
            decVideo = vid,
            decChunk = chk,
            horizon = L
        )
        return choice.coerceIn(0, max(0, repCount - 1))
    }

    // ===================== download =====================

    // ✅ 新增：只检查从某个 videoIndex 开始是否全部下载完
    private fun allVideosDownloadedFrom(startVid: Int): Boolean {
        val s = startVid.coerceIn(0, videos.size)
        for (i in s until videos.size) {
            val v = videos[i] ?: continue
            val cc = max(0, v.chunkCount)
            if (cc > 0 && v.transIndex < cc) return false
        }
        return true
    }

    private fun allVideosDownloaded(): Boolean {
        for (i in videos.indices) {
            val v = videos[i] ?: continue
            val cc = max(0, v.chunkCount)
            if (cc > 0 && v.transIndex < cc) return false
        }
        return true
    }

    private fun tryFinalizeIfReady() {
        // ✅ 只有 QoE 窗口结束后才允许最终上报
        if (!qoeWindowFinished.get()) return

        // ✅ 后半段必须下载完（从 playWindow 开始）
        if (!allVideosDownloadedFrom(playWindow)) return

        // ✅ 必须没有 inflight
        if (inflightChunks > 0) return

        // ✅ demand/queue 可能需要刷新一次，避免残留“已完成但仍在队列里”的状态
        try {
            rebuildDemandQueue()
        } catch (_: Throwable) {}

        // ✅ 队列也必须空
        if (!requestQueue.isEmpty()) return

        // ✅ 满足条件：最终只上报一次，然后停止继续发请求
        enqueueFinalMetricsOnce()
        stopSending.set(true)
    }

    private fun sendNextChunk(): Boolean {
        if (stopSending.get()) return false

        val parsed = mpd ?: return false
        val aset = parsed.periods[0].adaptationSets[0]
        val repCount = aset.representations.size
        if (repCount <= 0) return false

        rebuildDemandQueue()
        if (requestQueue.isEmpty()) {
            // 可能到了“后半段下载完毕”的状态
            tryFinalizeIfReady()
            return false
        }
        moveFirstSendableToHead()

        val st = requestQueue.front() ?: return false
        val vid = st.videoIndex
        val chk = st.chunkIndex

        // ✅ 改动：不再丢弃 vid >= playWindow
        // 仍然保留：vid < currIndex 的（已经切走/已播放过去）直接跳过
        if (vid < currIndex || vid >= downloadWindow) {
            requestQueue.dequeue()
            return true
        }

        val v = videos.getOrNull(vid) ?: run { requestQueue.dequeue(); return false }

        if (chk < v.transIndex) {
            requestQueue.dequeue()
            return true
        }

        val repIndex = selectRepByAbr(vid, chk, repCount)
        val rep = aset.representations[repIndex]
        if (rep.ranges.isEmpty() || chk !in rep.ranges.indices) {
            requestQueue.dequeue()
            return false
        }

        val range = rep.ranges[chk]
        val (b, e) = parseBytesRange(range) ?: run { requestQueue.dequeue(); return false }

        if (v.chunks == null || v.chunks!!.size != v.chunkCount) {
            v.chunks = arrayOfNulls(v.chunkCount)
        }

        val ck = (v.chunks!![chk] ?: Chunk()).apply {
            this.rep = rep
            this.requestSize = (e - b + 1)
            this.recvSize = 0L
            this.done = false
            this.failed = false
            this.consumedBytes = 0L
            this.frames = null
            this.nextFrameIdx = 0
            this.chunkDurSec = 0.0
            this.data.release()
            this.frameReady = null
        }
        v.chunks!![chk] = ck

        val url = UrlUtil.joinBase(config.baseUrl, rep.baseUrl)
        val req = DownloaderRequest(
            method = "GET",
            url = url,
            headers = mapOf(
                "range" to range,
                "tenantId" to config.tenantId,
                "clientId" to config.clientId
            ),
            requestType = RequestType.VIDEO_CHUNK,
            videoIndex = vid,
            chunkIndex = chk,
            repIndex = repIndex
        )

        downloadingVideo = vid
        downloadingChunk = chk
        downloadingRep = repIndex
        notifyDownloadUi()

        v.state = VideoState.TRANSMITTING
        v.lastRepIndex = repIndex
        v.bitrates?.set(chk, repIndex)

        maybeInitAllocator()
        val key = inflightKey(vid, chk)
        synchronized(inflightLock) {
            inflightMap[key] = InflightInfo(
                videoIndex = vid,
                chunkIndex = chk,
                repIndex = repIndex,
                durationSec = max(1e-9, chunkDurationS),
                requestSizeBytes = ck.requestSize,
                recvBytes = ck.recvSize
            )
        }

        downloader.send(req, tag = "video_chunk", cb = object : Downloader.Callback {
            override fun onBody(req: DownloaderRequest, data: ByteArray, call: XCall) {
                putCallForChunk(key, call)

                ck.data.write(data, 0, data.size)
                ck.recvSize += data.size.toLong()

                v.recvSize += data.size.toLong()
                recvSizeBytesAll += data.size.toLong()

                synchronized(inflightLock) {
                    inflightMap[key]?.let {
                        it.recvBytes = ck.recvSize
                        it.requestSizeBytes = ck.requestSize
                        it.repIndex = repIndex
                        it.durationSec = max(1e-9, chunkDurationS)
                    }
                }
                notifyDownloadUi()
            }

            override fun onComplete(req: DownloaderRequest, stats: DownloaderStats, error: Throwable?) {
                val dlMs = max(1L, stats.elapsedMs)

                if (dlMs >= TP_UPDATE_MIN_MS) {
                    val now = SystemClock.elapsedRealtime()
                    if (now - lastTpUpdateMs >= TP_UPDATE_MIN_MS) {
                        val sec = dlMs.toDouble() / 1000.0
                        val bps = if (sec > 1e-9) (stats.recvBodySize.toDouble() * 8.0 / sec) else 0.0
                        if (bps.isFinite() && bps > 0.0) {
                            lastThroughputBps = bps
                            lastTpUpdateMs = now
                        }
                    }
                }

                if (error != null) {
                    ck.failed = true
                    ck.done = false
                    v.state = VideoState.PAUSING
                } else {
                    ck.done = true
                    ck.failed = false
                    v.state = VideoState.PAUSING
                    v.transIndex = max(v.transIndex, chk + 1)

                    val repMoovBytes = ck.rep?.moovBytes
                    val chunkBytes = ck.data.toByteArray()
                    if (repMoovBytes != null && chunkBytes.isNotEmpty()) {
                        val parsedFrames = Mp4FragParser.parseFramesFromChunk(repMoovBytes, chunkBytes)
                        if (parsedFrames != null) {
                            ck.frames = parsedFrames.frames
                            ck.chunkDurSec = parsedFrames.durSec
                            ck.markAllFramesReady()
                        } else ck.frames = null
                    } else ck.frames = null

                    ck.freeDownloadedBytes()
                    abr.onChunkDownloaded(bytes = stats.recvBodySize, dlMs = dlMs)
                }

                removeCallForChunk(key)
                synchronized(inflightLock) { inflightMap.remove(key) }
                inflightChunks = max(0, inflightChunks - 1)

                if (downloadingVideo == vid && downloadingChunk == chk) {
                    downloadingVideo = -1
                    downloadingChunk = -1
                    downloadingRep = -1
                }
                notifyDownloadUi()

                // ✅ 不再用 allVideosDownloaded() 做全局停止（因为你可能不下载 currIndex 之前的全部 chunk）
                // 只在 QoE 窗口结束后，用 tryFinalizeIfReady() 来决定最终上报
                while (!stopSending.get() && inflightChunks < maxInflight) {
                    val sent = sendNextChunk()
                    if (!sent) break
                    inflightChunks++
                }

                // 兜底：如果队列空、无 inflight，也检查下是否该 finalize
                tryFinalizeIfReady()
            }
        })

        requestQueue.dequeue()
        return true
    }

    // ===================== consumer =====================

    private fun startConsumer() {
        if (running.getAndSet(true)) return
        consumerThread = Thread {
            try { consumerLoop() }
            catch (t: Throwable) { logger.e(TAG, "consumerLoop crashed: ${t.message}", t) }
        }.apply {
            name = "XPlayerConsumer"
            isDaemon = true
            start()
        }
    }

    private fun stopConsumer() {
        running.set(false)
        try { consumerThread?.interrupt() } catch (_: Throwable) {}
        consumerThread = null
    }

    /**
     * ✅ 核心改动（保持你原来需求）：
     * - QoE/Waste 只在“消耗一帧”后更新
     * - consumer 只播放到 playWindow 为止
     * - 但不再立刻上报：只打标记 qoeWindowFinished=true，下载线程继续拉完后半段再上报
     */
    private fun consumerLoop() {
        var tick = 0L
        val uiEveryNTick = 30

        while (running.get()) {
            if (currIndex >= playWindow) {
                // ✅ 窗口结束：只做 snapshot/log + 标记结束，不立刻上报
                updateWindowQoeWasteSnapshot()
                logQoeAndWasteForWindow()

                qoeWindowFinished.set(true)   // ✅ 关键：让 tryFinalizeIfReady 生效
                running.set(false)

                enqueueFinalMetricsOnce()
                // 触发一次 finalize 检查（可能后半段早就下载完了）
                tryFinalizeIfReady()
                return
            }

            val v = videos[currIndex] ?: run { currIndex++; return }
            val chunkCount = max(0, v.chunkCount)
            var chunkIdx = max(0, v.consumedIndex + 1)
            var switchedVideo = false

            while (running.get() && !switchedVideo) {
                if (chunkIdx >= chunkCount) {
                    finishAndNextVideo(v)
                    switchedVideo = true
                    break
                }

                val ck = v.chunks?.getOrNull(chunkIdx)
                if (ck == null || ck.failed || !ck.done || ck.frames.isNullOrEmpty()) {
                    rebufferingTimeMsWin += TICK_MS
                    if (chunkIdx == 0 && v.playedTime <= 1e-9) startTimeMsWin += TICK_MS
                    v.wallTs += (TICK_MS / 1000.0)

                    if (shouldSwitch(v.switchModel, v.wallTs)) {
                        cancelInflightForVideo(currIndex)
                        finishAndNextVideo(v)
                        switchedVideo = true
                        break
                    }

                    if ((tick % uiEveryNTick) == 0L) notifyPlaybackUi()
                    Thread.sleep(TICK_MS)
                    tick++
                    continue
                }

                v.consumedIndex = chunkIdx
                val frames: List<FrameInfo> = ck.frames ?: emptyList()

                for (f in ck.nextFrameIdx until frames.size) {
                    if (!running.get()) break

                    if (shouldSwitch(v.switchModel, v.wallTs)) {
                        cancelInflightForVideo(currIndex)
                        finishAndNextVideo(v)
                        switchedVideo = true
                        break
                    }

                    val frame = frames[f]
                    val bytes = frame.bytes.toLong()

                    consumeSizeBytesWin += bytes
                    consumeSizeBytesAll += bytes
                    ck.consumedBytes += bytes

                    playedTimeSecWin += frame.durSec
                    v.playedTime += frame.durSec
                    v.wallTs += frame.durSec

                    v.bufferedTime = estimateBufferedTime(v)
                    ck.nextFrameIdx = f + 1

                    // ✅ 仍然保持：每消耗一帧就更新 QoE/Waste
                    updateWindowQoeWasteSnapshot()

                    if ((tick % uiEveryNTick) == 0L) notifyPlaybackUi()

                    val waitMs = max(1L, (frame.durSec * 1000.0).toLong())
                    Thread.sleep(waitMs)
                    tick++
                }

                if (switchedVideo) break

                v.chunks?.set(chunkIdx, null)
                chunkIdx++
            }
        }
    }

    private fun finishAndNextVideo(v: VideoCtx) {
        if (v.state == VideoState.FINISH) return
        v.state = VideoState.FINISH
        currIndex += 1
        allocRatiosPermille = clampRatiosFromCurrIndex(allocRatiosPermille)
        notifyPlaybackUi()
    }

    private fun estimateBufferedTime(v: VideoCtx): Double {
        val downloadedPrefix = max(0, v.transIndex)
        val consumed = max(-1, v.consumedIndex)
        val ahead = max(0, downloadedPrefix - (consumed + 1))
        return ahead * chunkDurationS
    }

    private fun shouldSwitch(sm: SwitchModel?, tPlayed: Double): Boolean {
        if (sm == null) return false
        return try {
            val m = sm::class.java.methods.firstOrNull { it.name == "shouldSwitch" && it.parameterTypes.size == 1 }
            if (m != null) {
                (m.invoke(sm, tPlayed) as? Boolean) ?: false
            } else {
                val f = sm::class.java.fields.firstOrNull { it.name == "tSwitch" }
                val ts = (f?.get(sm) as? Double) ?: Double.POSITIVE_INFINITY
                tPlayed >= ts
            }
        } catch (_: Throwable) { false }
    }

    // ===================== UI snapshots =====================

    private fun notifyPlaybackUi() {
        val v = videos.getOrNull(currIndex)
        val chunkCount = v?.chunkCount ?: 0
        val snap = XPlayerUiCallback.PlaybackSnapshot(
            currIndex = currIndex,
            playedTimeSec = v?.playedTime ?: 0.0,
            bufferedTimeSec = v?.bufferedTime ?: 0.0,
            rebufferingTimeSec = rebufferingTimeMsWin / 1000.0,
            startTimeSec = startTimeMsWin / 1000.0,
            consumedIndex = v?.consumedIndex ?: -1,
            transIndex = v?.transIndex ?: 0,
            chunkCount = chunkCount
        )
        uiCallback?.onPlaybackUpdate(snap)
        maybePushCacheViewUi()
    }

    private fun notifyDownloadUi() {
        val snap = XPlayerUiCallback.DownloadSnapshot(
            inflight = inflightChunks,
            queueSize = requestQueue.getSize(),
            queueCap = requestQueue.getCapacity(),
            downloadingVideo = downloadingVideo,
            downloadingChunk = downloadingChunk,
            downloadingRep = downloadingRep,
            recvBytes = recvSizeBytesAll,
            consumeBytes = consumeSizeBytesWin,
            qoeWin = qoeWinLatest,
            wasteRateWin = wasteRateWinLatest
        )
        uiCallback?.onDownloadUpdate(snap)
        maybePushCacheViewUi()
    }

    // ===================== ✅ cache view 推送（保持只看 playWindow） =====================

    private val CACHE_UI_MIN_MS = 200L
    @Volatile private var lastCacheUiMs: Long = 0L

    private fun maybePushCacheViewUi() {
        val now = SystemClock.elapsedRealtime()
        if (now - lastCacheUiMs < CACHE_UI_MIN_MS) return
        lastCacheUiMs = now

        val snap = buildCacheSnapshot() ?: return
        uiCallback?.onCacheViewUpdate(snap)
    }

    private fun buildCacheSnapshot(): XPlayerUiCallback.CacheSnapshot? {
        val cw = playWindow.coerceAtLeast(0)
        if (cw <= 0) return null

        val chunkCount = videos.getOrNull(0)?.chunkCount ?: 0
        if (chunkCount <= 0) return null

        val states = IntArray(cw * chunkCount) { XPlayerUiCallback.CacheState.EMPTY }
        val reps = IntArray(cw * chunkCount) { 0 }

        val queuedSet = HashSet<Long>()
        run {
            val n = requestQueue.getSize()
            for (i in 0 until n) {
                val st = requestQueue.peekAt(i) ?: continue
                if (st.videoIndex !in 0 until cw) continue
                if (st.chunkIndex !in 0 until chunkCount) continue
                val key = inflightKey(st.videoIndex, st.chunkIndex)
                queuedSet.add(key)
            }
        }

        val inflightSet = HashSet<Long>()
        synchronized(inflightLock) {
            for ((k, info) in inflightMap) {
                if (info.videoIndex !in 0 until cw) continue
                if (info.chunkIndex !in 0 until chunkCount) continue
                inflightSet.add(k)
            }
        }

        for (vIdx in 0 until cw) {
            val v = videos.getOrNull(vIdx)
            val consumedIdx = v?.consumedIndex ?: -1
            val transIdx = v?.transIndex ?: 0

            for (cIdx in 0 until chunkCount) {
                val flat = vIdx * chunkCount + cIdx

                val rep = v?.bitrates?.getOrNull(cIdx) ?: 0
                reps[flat] = rep

                if (cIdx <= consumedIdx) {
                    states[flat] = XPlayerUiCallback.CacheState.CONSUMED
                    continue
                }

                val ck = v?.chunks?.getOrNull(cIdx)
                if (ck != null && ck.failed) {
                    states[flat] = XPlayerUiCallback.CacheState.FAILED
                    continue
                }

                val k = inflightKey(vIdx, cIdx)
                if (inflightSet.contains(k)) {
                    states[flat] = XPlayerUiCallback.CacheState.INFLIGHT
                    continue
                }

                if (cIdx < transIdx) {
                    states[flat] = XPlayerUiCallback.CacheState.DONE
                    continue
                }

                if (queuedSet.contains(k)) {
                    states[flat] = XPlayerUiCallback.CacheState.QUEUED
                    continue
                }
            }
        }

        return XPlayerUiCallback.CacheSnapshot(
            playWindow = cw,
            chunkCount = chunkCount,
            currIndex = currIndex,
            states = states,
            repIndex = reps
        )
    }

    // ===================== ✅ QoE/Waste：只在 consume 一帧时调用（保持只算 playWindow） =====================

    private fun updateWindowQoeWasteSnapshot() {
        try {
            var sumR = 0.0
            var smoothSum = 0.0
            var recvWin = 0L

            val played = max(1e-6, playedTimeSecWin)

            for (i in 0 until min(playWindow, videos.size)) { // ✅ 仍然只算窗口内
                val v = videos[i] ?: continue
                recvWin += v.recvSize
                if (v.consumedIndex < 0) continue

                var lastR = -1.0
                for (j in 0..v.consumedIndex) {
                    val repIdx = v.bitrates?.getOrNull(j) ?: 0
                    val brKbps = abr.bitrates.getOrNull(repIdx) ?: 0
                    val rk = brKbps / 1000.0

                    var factor = 1.0
                    if (j == v.consumedIndex) {
                        val playedInChunk = (v.playedTime - j * chunkDurationS) / chunkDurationS
                        factor = playedInChunk.coerceIn(0.0, 1.0)
                    }

                    sumR += rk * factor * chunkDurationS
                    if (lastR >= 0.0) smoothSum += abs(rk - lastR)
                    lastR = rk
                }
            }

            val totalRebufS = rebufferingTimeMsWin / 1000.0
            val qoe = (sumR / chunkDurationS) - REBUF_PEN * totalRebufS - SMOOTH_PEN * smoothSum

            val consumeWin = consumeSizeBytesWin
            val wasteRate = if (recvWin > 0L) {
                (1.0 - consumeWin.toDouble() / recvWin.toDouble()).coerceIn(0.0, 1.0)
            } else 0.0

            val wasteBytes = max(0L, recvWin - consumeWin)
            val avgR = sumR / played

            qoeWinLatest = if (qoe.isFinite()) qoe else 0.0
            wasteRateWinLatest = if (wasteRate.isFinite()) wasteRate else 0.0

            avgBitrateWinLatestMbps = if (avgR.isFinite()) avgR else 0.0
            smoothSumWinLatestMbps = if (smoothSum.isFinite()) smoothSum else 0.0
            recvBytesWinLatest = recvWin
            wasteBytesWinLatest = wasteBytes
        } catch (_: Throwable) {}
    }

    // ===================== ✅ 最终只上报一次 =====================

    private fun enqueueFinalMetricsOnce() {
        logger.i(TAG, "enqueueFinalMetricsOnce: called, sessionId=$sessionId, currIndex=$currIndex, playWindow=$playWindow")
        if (finalReported.getAndSet(true)) return
        val u = uploader ?: return

        val report = JSONObject().apply {
            put("type", "xplayer_final")
            put("session_id", sessionId)
            put("ts_ms", System.currentTimeMillis())
            put("uptime_ms", SystemClock.elapsedRealtime())
            put("session_start_ms", sessionStartMs)

            put("group", testGroupName)
            put("net_condition", netCondition)
            put("is_weak_network", isWeakNetwork)

            put("play_window", playWindow)
            put("curr_index", currIndex)
            put("final", true)

            // ======= final window metrics =======
            put("qoe_win", qoeWinLatest)
            put("waste_rate_win", wasteRateWinLatest)
            put("avg_bitrate_win_mbps", avgBitrateWinLatestMbps)
            put("smooth_sum_win_mbps", smoothSumWinLatestMbps)

            put("played_time_win_s", playedTimeSecWin)
            put("rebuffer_time_win_s", rebufferingTimeMsWin / 1000.0)
            put("start_time_win_s", startTimeMsWin / 1000.0)

            put("recv_bytes_win", recvBytesWinLatest)
            put("consume_bytes_win", consumeSizeBytesWin)
            put("waste_bytes_win", wasteBytesWinLatest)

            // ======= totals =======
            put("recv_bytes_all", recvSizeBytesAll)
            put("consume_bytes_all", consumeSizeBytesAll)

            // alloc snapshot（保持只上传窗口内也行；你要全量的话把 n 改成 ratios.size）
            try {
                val arr = JSONArray()
                val ratios = allocRatiosPermille
                val n = min(ratios.size, playWindow)
                for (i in 0 until n) arr.put(ratios[i])
                put("alloc_permille", arr)
            } catch (_: Throwable) {}

            try {
                put("bitrate_details", buildBitrateDetailsJson())
            } catch (_: Throwable) {}
        }

        u.enqueue(report)
    }

    // ===================== QoE/Waste log（窗口结束） =====================

    private fun logQoeAndWasteForWindow() {
        var sumR = 0.0
        var smoothSum = 0.0
        var recvWin = 0L

        val sb = StringBuilder()
        var firstVideo = true

        for (i in 0 until min(playWindow, videos.size)) {
            val v = videos[i] ?: continue
            recvWin += v.recvSize
            if (v.consumedIndex < 0) continue

            if (!firstVideo) sb.append("| ")
            firstVideo = false

            var lastR = -1.0
            for (j in 0..v.consumedIndex) {
                val repIdx = v.bitrates?.getOrNull(j) ?: 0
                val brKbps = abr.bitrates.getOrNull(repIdx) ?: 0
                val rk = brKbps / 1000.0

                var factor = 1.0
                if (j == v.consumedIndex) {
                    val playedInChunk = (v.playedTime - j * chunkDurationS) / chunkDurationS
                    factor = playedInChunk.coerceIn(0.0, 1.0)
                }

                sumR += rk * factor * chunkDurationS
                if (lastR >= 0.0) smoothSum += abs(rk - lastR)
                lastR = rk

                sb.append(String.format("%.2f ", rk))
            }
        }

        val totalRebufS = rebufferingTimeMsWin / 1000.0
        val startTimeS = startTimeMsWin / 1000.0
        val played = max(1e-6, playedTimeSecWin)

        val avgR = sumR / played
        val qoe = (sumR / chunkDurationS) - REBUF_PEN * totalRebufS - SMOOTH_PEN * smoothSum

        val consumeWin = consumeSizeBytesWin
        val wasteRate = if (recvWin > 0L) {
            (1.0 - consumeWin.toDouble() / recvWin.toDouble()).coerceIn(0.0, 1.0)
        } else 0.0
        val wasteBytes = max(0L, recvWin - consumeWin)

        logger.i(
            "QoE",
            String.format(
                "window=%d, qoe=%.3f, avg_bitrate=%.3fMbps, switch=%.3f, rebuffer=%.3fs, start=%.3fs, " +
                        "bitrates={%s}, recv_win=%s, consume_win=%s, waste_rate=%.3f, waste_bytes=%s",
                playWindow, qoe, avgR, smoothSum, totalRebufS, startTimeS,
                sb.toString(), fmtBytes(recvWin), fmtBytes(consumeWin), wasteRate, fmtBytes(wasteBytes)
            )
        )
    }

    private fun fmtBytes(bytes: Long): String {
        val k = 1024.0
        var v = bytes.toDouble()
        var unit = "B"
        if (v >= k) { v /= k; unit = "KiB" }
        if (v >= k) { v /= k; unit = "MiB" }
        if (v >= k) { v /= k; unit = "GiB" }
        return String.format("%.3f%s", v, unit)
    }

    private fun parseRange(s: String): Pair<Long, Long>? {
        val parts = s.split("-")
        if (parts.size != 2) return null
        val a = parts[0].trim().toLongOrNull() ?: return null
        val b = parts[1].trim().toLongOrNull() ?: return null
        return a to b
    }

    private fun parseBytesRange(s: String): Pair<Long, Long>? {
        val t = s.trim()
        if (!t.startsWith("bytes=")) return null
        val r = t.removePrefix("bytes=").trim()
        val parts = r.split("-")
        if (parts.size != 2) return null
        val b = parts[0].trim().toLongOrNull() ?: return null
        val e = parts[1].trim().toLongOrNull() ?: return null
        if (e < b) return null
        return b to e
    }

    private fun buildBitrateDetailsJson(): JSONArray {
        val arr = JSONArray()
        val nV = min(playWindow, videos.size)

        for (i in 0 until nV) {
            val v = videos.getOrNull(i) ?: continue
            val ci = v.consumedIndex
            if (ci < 0) continue

            val reps = JSONArray()
            val kbps = JSONArray()
            val mbps = JSONArray()

            var lastFactor = 1.0

            for (j in 0..ci) {
                val repIdx = v.bitrates?.getOrNull(j) ?: 0
                val brKbps = abr.bitrates.getOrNull(repIdx) ?: 0
                val rkMbps = brKbps / 1000.0

                if (j == ci) {
                    val playedInChunk = (v.playedTime - j * chunkDurationS) / chunkDurationS
                    lastFactor = playedInChunk.coerceIn(0.0, 1.0)
                }

                reps.put(repIdx)
                kbps.put(brKbps)
                mbps.put(rkMbps)
            }

            val obj = JSONObject().apply {
                put("vid", i)
                put("consumed_index", ci)
                put("trans_index", v.transIndex)
                put("played_time_s", v.playedTime)
                put("wall_ts_s", v.wallTs)
                put("last_chunk_factor", lastFactor)

                put("rep_idx", reps)
                put("kbps", kbps)
                put("mbps", mbps)
            }
            arr.put(obj)
        }

        return arr
    }
}
