package com.example.xquicdemo.xplayer.abr

import androidx.annotation.OptIn
import androidx.media3.common.util.Log
import androidx.media3.common.util.UnstableApi
import com.example.xquicdemo.xplayer.network.RequestQueue
import com.example.xquicdemo.xplayer.video.VideoCtx
import com.lizhi.component.net.xquic.utils.XLogUtils
import kotlin.math.abs
import kotlin.math.floor
import kotlin.math.max
import kotlin.math.min

/**
 * Kotlin version of short-video MPC / RobustMPC (fixed bw).
 *
 * Key behaviors aligned with xqc_abr_mpc.c:
 *  - bandwidth is a FIXED estimate (harmonic mean tail; robust uses / (1+max_error_tail))
 *  - smooth penalty across videos (adjacent chunks in play order)
 *  - decide bitrate for a specific (decVideo, decChunk)
 *  - horizon download order: decision chunk first, then fill by play order
 *  - QoE evaluation uses play_seq (downloaded + horizon pending)
 *  - after best_seq, write back (duration, request_size, rep_index) into request_queue by (v,c)
 */
@OptIn(UnstableApi::class)
class AbrCtx(
    private val tpWinLen: Int = 3,
    private val errWinLen: Int = 3,
) {
    companion object {
        private const val TAG = "AbrCtx"
    }

    // ========= public knobs =========
    var useRobustMpc: Boolean = false
    var minBwEstMbps: Double = 0.2            // MIN_BW_Mbps in C
    var mpcTpTail: Int = 8                    // MPC_TP_TAIL
    var horizonDefault: Int = 3               // typical L
    var rebufPenalty: Double = 150.0          // REBUF_PEN
    var smoothPenalty: Double = 1.0           // SMOOTH_PEN

    // ========= runtime trace =========
    /**
     * 0: off
     * 1: key steps + best result
     * 2: very verbose (includes per-seq QoE; may be huge if ratesCount^L is large)
     */
    var traceEnabled: Boolean = true
    var traceLevel: Int = 1

    // ========= bitrate ladder =========
    // XPlayer 会把 MPD ladder(kbps) 写入这里
    var bitrateNums: Int = 0
    val bitrates: IntArray = IntArray(64) { 0 } // kbps

    // ========= throughput / error history =========
    private val recentTpMbps = DoubleArray(max(1, tpWinLen)) { 0.0 }
    private var tpLen: Int = 0

    private val recentErr = DoubleArray(max(1, errWinLen)) { 0.0 }
    private var errLen: Int = 0

    // ========= smooth baseline across videos =========
    // 表示“上一次播放的 chunk 的 repIndex”，用于 smooth penalty 起点
    var lastQualityIdx: Int = 0

    // ============== public API ==============

    /**
     * 在“一个 chunk 下载完成”时调用：用 bytes / dlMs 计算吞吐，更新窗口并估计误差。
     *
     * @param bytes    chunk recv bytes（或该请求的 bytes）
     * @param dlMs     下载耗时 ms（>=1）
     */
    fun onChunkDownloaded(bytes: Long, dlMs: Long) {
        if (bytes <= 0 || dlMs <= 0) return

        val tpMbps = bytesToMbps(bytes, dlMs)

        val tailN = min(tpLen, min(mpcTpTail, tpLen))
        val prevEst = harmonicMeanTail(recentTpMbps, tpLen, tailN)
        val err = if (prevEst > minBwEstMbps) relativeError(prevEst, tpMbps) else 0.0

        pushTp(tpMbps)
        pushErr(err)

        if (traceEnabled && traceLevel >= 2) {
            tlog(
                "onChunkDownloaded: bytes=$bytes dlMs=$dlMs tp=%.3fMbps prevEst=%.3fMbps err=%.3f tpWin=%s errWin=%s".format(
                    tpMbps, prevEst, err, dumpWin(recentTpMbps, tpLen), dumpWin(recentErr, errLen)
                )
            )
        }
    }

    /**
     * MPC 决策：为 (decVideo, decChunk) 选择 repIndex，并写回 requestQueue 的 horizon 若干项。
     *
     * 返回：决策 chunk 的 repIndex（qidx）
     */
    fun selectRepForChunk(
        videos: Array<VideoCtx?>,
        currIndex: Int,
        requestQueue: RequestQueue,
        chunkDurationS: Double,
        decVideo: Int,
        decChunk: Int,
        horizon: Int = horizonDefault,
    ): Int {
        val ratesCount = bitrateNums
        if (ratesCount <= 0) return 0

        val qSize = requestQueue.getSize()
        if (qSize <= 0) return 0
        if (tpLen <= 0) {
            if (traceEnabled && traceLevel >= 1) {
                tlog("selectRepForChunk: tpLen=0 -> choose lowest (0).")
            }
            return 0
        }

        val L0 = min(horizon, qSize)
        if (L0 <= 0) return 0

        if (traceEnabled && traceLevel >= 1) {
            tlog(
                "=== MPC decide (decVideo=$decVideo, decChunk=$decChunk), currIndex=$currIndex, qSize=$qSize, L0=$L0, chunkDur=%.3fs, robust=$useRobustMpc ===".format(
                    chunkDurationS
                )
            )
            tlog("ladder(kbps) ratesCount=$ratesCount: ${dumpLadderKbps(ratesCount)}")
            tlog("tpWin(len=$tpLen): ${dumpWin(recentTpMbps, tpLen)}")
            tlog("errWin(len=$errLen): ${dumpWin(recentErr, errLen)}")
        }

        // 1) build play_seq (downloaded + pending within horizon)
        val playSeq = buildPlaySequenceFromQueue(
            videos = videos,
            currIndex = currIndex,
            requestQueue = requestQueue,
            L = L0,
            chunkDurationS = chunkDurationS
        )
        if (playSeq.isEmpty()) {
            if (traceEnabled && traceLevel >= 1) tlog("playSeq empty -> choose 0")
            return 0
        }

        // 2) build horizon req list: decision-first then fill by play order
        val reqList = buildHorizonDecisionFirst(
            playSeq = playSeq,
            L = L0,
            decVideo = decVideo,
            decChunk = decChunk
        )
        if (reqList.isEmpty()) {
            if (traceEnabled && traceLevel >= 1) tlog("reqList empty -> choose 0")
            return 0
        }
        val L = reqList.size

        // 3) filter play_seq: keep downloaded + those pending in reqList
        val filteredPlay = filterPlaySeqForHorizon(playSeq, reqList)
        if (filteredPlay.isEmpty()) {
            if (traceEnabled && traceLevel >= 1) tlog("filteredPlay empty -> choose 0")
            return 0
        }

        if (traceEnabled && traceLevel >= 1) {
            tlog("playSeq(size=${playSeq.size}): ${dumpPlaySeq(playSeq)}")
            tlog("reqList(L=$L decision-first): ${dumpReqList(reqList)}")
            tlog("filteredPlay(size=${filteredPlay.size}): ${dumpPlaySeq(filteredPlay)}")
        }

        // 4) fixed bw estimate
        val bwFixed = estimateFixedBwMbps(
            useRobust = useRobustMpc,
            minBw = minBwEstMbps
        )

        if (traceEnabled && traceLevel >= 1) {
            tlog("bwFixed=%.3f Mbps (minBw=%.3f, tail=%d, robust=%s)".format(bwFixed, minBwEstMbps, min(mpcTpTail, tpLen), useRobustMpc))
        }

        // 5) enumerate sequences of length L, each element in [0..ratesCount-1]
        val bestSeq = IntArray(L) { 0 }
        var bestQoe = Double.NEGATIVE_INFINITY

        val seq = IntArray(L) { 0 }
        val tDone = DoubleArray(L)

        val totalComb = powInt(ratesCount, L)
        if (traceEnabled && traceLevel >= 1) {
            tlog("enumerate: ratesCount^L = $ratesCount^$L = $totalComb combos")
            if (traceLevel >= 2 && totalComb > 20000) {
                tlog("WARNING: traceLevel=2 will print per-seq QoE; combos=$totalComb may spam logs.")
            }
        }

        var iter = 0L
        while (true) {
            computeDoneTimesFixedBw(
                seq = seq,
                bitratesKbps = bitrates,
                ratesCount = ratesCount,
                bwFixedMbps = bwFixed,
                chunkDurationS = chunkDurationS,
                tDoneOut = tDone
            )

            val qoe = evalShortVideoQoe(
                seq = seq,
                bitratesKbps = bitrates,
                ratesCount = ratesCount,
                lastQualityIdx = lastQualityIdx,
                reqList = reqList,
                tDone = tDone,
                playSeq = filteredPlay,
                rebufPenalty = rebufPenalty,
                smoothPenalty = smoothPenalty,
                chunkDurationS = chunkDurationS
            )

            if (traceEnabled && traceLevel >= 2) {
                tlog("seq#${iter}: ${dumpSeq(seq)} qoe=%.6f tDone=%s".format(qoe, dumpDoneTimes(tDone)))
            }

            if (qoe > bestQoe) {
                bestQoe = qoe
                for (i in 0 until L) bestSeq[i] = seq[i]
            }

            iter++

            // mixed-radix increment
            var pos = L - 1
            while (pos >= 0) {
                seq[pos]++
                if (seq[pos] < ratesCount) break
                seq[pos] = 0
                pos--
            }
            if (pos < 0) break
        }

        if (traceEnabled && traceLevel >= 1) {
            tlog("BEST: qoe=%.6f bestSeq=${dumpSeq(bestSeq)}".format(bestQoe))
            tlog("BEST mapping: ${dumpBestMapping(reqList, bestSeq, ratesCount)}")
        }

        // 6) writeback requestQueue: set duration/requestSize/repIndex for reqList items
        fillRequestQueueByReqList(
            requestQueue = requestQueue,
            reqList = reqList,
            bestSeq = bestSeq,
            ratesCount = ratesCount,
            chunkDurationS = chunkDurationS
        )

        // 7) return decision qidx for (decVideo, decChunk)
        val posDec = reqList.indexOfFirst { it.videoIndex == decVideo && it.chunkIndex == decChunk }
        var choice = if (posDec >= 0) bestSeq[posDec] else lastQualityIdx
        if (choice < 0) choice = 0
        if (choice >= ratesCount) choice = ratesCount - 1

        if (traceEnabled && traceLevel >= 1) {
            tlog("RETURN choice=$choice for (v=$decVideo,c=$decChunk)")
        }

        return choice
    }

    // ============== internal structures ==============

    data class VC(val videoIndex: Int, val chunkIndex: Int)
    data class PlayChunk(
        val videoIndex: Int,
        val chunkIndex: Int,
        val isDownloaded: Boolean,
        val repIndex: Int, // downloaded -> >=0, pending -> -1
    )

    // ============== helpers (build play seq) ==============

    /**
     * Kotlin 对齐你 C 版的 xqc_build_play_sequence_from_queue：
     * - downloaded 判断：chunkIndex < video.transIndex
     * - pending 判断：在队头 L 个请求里出现
     * - 播放顺序：从 currIndex 开始，按 videoIndex 递增；每个视频按 chunkIndex 递增
     * - curr 视频起点：floor(playedTime / chunkDur)
     */
    private fun buildPlaySequenceFromQueue(
        videos: Array<VideoCtx?>,
        currIndex: Int,
        requestQueue: RequestQueue,
        L: Int,
        chunkDurationS: Double
    ): List<PlayChunk> {
        val dur = if (chunkDurationS > 1e-9) chunkDurationS else 1.0
        val qSize = requestQueue.getSize()
        val Luse = min(L, qSize)
        if (Luse <= 0) return emptyList()

        // 收集队头 L 个请求集合
        val pendingSet = HashSet<VC>(Luse * 2)
        var maxVideo = currIndex
        val maxChunk = HashMap<Int, Int>() // video -> maxChunkExclusive
        for (i in 0 until Luse) {
            val st = requestQueue.peekAt(i) ?: continue
            val v = st.videoIndex
            val c = st.chunkIndex
            pendingSet.add(VC(v, c))
            maxVideo = max(maxVideo, v)
            val end = c + 1
            val prev = maxChunk[v]
            if (prev == null || end > prev) maxChunk[v] = end
        }

        val out = ArrayList<PlayChunk>(256)

        for (v in currIndex..maxVideo) {
            val vc = videos.getOrNull(v) ?: continue
            val chunkCount = vc.chunkCount
            if (chunkCount <= 0) continue

            val mc = maxChunk[v] ?: vc.transIndex
            if (mc <= 0) continue

            var startC = 0
            if (v == currIndex) {
                val pt = max(0.0, vc.playedTime)
                startC = floor(pt / dur).toInt().coerceAtLeast(0)
                if (startC >= chunkCount) continue
            }
            if (startC >= mc) continue

            val upper = min(mc, chunkCount)
            for (c in startC until upper) {
                val downloaded = c < vc.transIndex
                val repIdx = if (downloaded) {
                    vc.bitrates?.getOrNull(c) ?: 0
                } else -1

                val pending = !downloaded && pendingSet.contains(VC(v, c))
                if (downloaded || pending) {
                    out.add(
                        PlayChunk(
                            videoIndex = v,
                            chunkIndex = c,
                            isDownloaded = downloaded,
                            repIndex = repIdx
                        )
                    )
                }
            }
        }
        return out
    }

    private fun buildHorizonDecisionFirst(
        playSeq: List<PlayChunk>,
        L: Int,
        decVideo: Int,
        decChunk: Int
    ): List<VC> {
        if (L <= 0) return emptyList()
        val req = ArrayList<VC>(L)

        // decision chunk first
        req.add(VC(decVideo, decChunk))

        for (it in playSeq) {
            if (req.size >= L) break
            if (it.isDownloaded) continue
            if (it.videoIndex == decVideo && it.chunkIndex == decChunk) continue
            val vc = VC(it.videoIndex, it.chunkIndex)
            if (req.any { r -> r.videoIndex == vc.videoIndex && r.chunkIndex == vc.chunkIndex }) continue
            req.add(vc)
        }
        return req
    }

    private fun filterPlaySeqForHorizon(playSeq: List<PlayChunk>, reqList: List<VC>): List<PlayChunk> {
        val reqSet = HashSet<VC>(reqList.size * 2)
        reqSet.addAll(reqList)

        val out = ArrayList<PlayChunk>(playSeq.size)
        for (it in playSeq) {
            if (it.isDownloaded) {
                out.add(it)
            } else {
                if (reqSet.contains(VC(it.videoIndex, it.chunkIndex))) out.add(it)
            }
        }
        return out
    }

    // ============== fixed bw MPC core ==============

    private fun computeDoneTimesFixedBw(
        seq: IntArray,
        bitratesKbps: IntArray,
        ratesCount: Int,
        bwFixedMbps: Double,
        chunkDurationS: Double,
        tDoneOut: DoubleArray
    ) {
        val bw = if (bwFixedMbps > 1e-9) bwFixedMbps else 1e-9
        var t = 0.0
        for (i in seq.indices) {
            var q = seq[i]
            if (q < 0) q = 0
            if (q >= ratesCount) q = ratesCount - 1
            val brKbps = bitratesKbps[q].toDouble()
            val sizeMbit = (brKbps / 1000.0) * chunkDurationS
            val dl = max(0.0, sizeMbit / bw)
            t += dl
            tDoneOut[i] = t
        }
    }

    /**
     * 注意：这里的 QoE 形式是 “sum bitrate(Mbps) - rebufPenalty*stall - smoothPenalty*smooth(Mbps)”
     * 你现在的 XPlayer 里 QoE 公式不完全一样（那里是 sumR/chunkDur 等），但这份 AbrCtx 是对齐你 C 版 MPC 的。
     */
    private fun evalShortVideoQoe(
        seq: IntArray,
        bitratesKbps: IntArray,
        ratesCount: Int,
        lastQualityIdx: Int,
        reqList: List<VC>,
        tDone: DoubleArray,
        playSeq: List<PlayChunk>,
        rebufPenalty: Double,
        smoothPenalty: Double,
        chunkDurationS: Double
    ): Double {
        var wall = 0.0
        var stall = 0.0
        var sumBrKbps = 0.0
        var smoothDiffKbps = 0.0

        var prevVideo = -1
        var prevBr = 0.0   // 当前视频内上一块的 bitrate（kbps）

        for (it in playSeq) {
            val qidx: Int
            val avail: Double

            if (it.isDownloaded) {
                qidx = it.repIndex.coerceIn(0, max(0, ratesCount - 1))
                avail = 0.0
            } else {
                val pos = findReqPos(reqList, it.videoIndex, it.chunkIndex)
                if (pos >= 0) {
                    qidx = seq[pos].coerceIn(0, max(0, ratesCount - 1))
                    avail = tDone[pos]
                } else {
                    qidx = 0
                    avail = 1e18
                }
            }

            val br = bitratesKbps[qidx].toDouble()  // kbps

            // ✅ smooth penalty：只在“同一视频内”计算
            if (it.videoIndex == prevVideo) {
                smoothDiffKbps += abs(br - prevBr)
            } else {
                // 新视频开始：不与上一个视频做 smooth
                prevVideo = it.videoIndex
            }
            prevBr = br

            // rebuffer if not ready
            if (wall < avail) {
                stall += (avail - wall)
                wall = avail
            }
            wall += chunkDurationS
            sumBrKbps += br
        }

        val sumBrMbps = sumBrKbps / 1000.0
        val smoothMbps = smoothDiffKbps / 1000.0
        return sumBrMbps - rebufPenalty * stall - smoothPenalty * smoothMbps
    }

    private fun fillRequestQueueByReqList(
        requestQueue: RequestQueue,
        reqList: List<VC>,
        bestSeq: IntArray,
        ratesCount: Int,
        chunkDurationS: Double
    ) {
        val qn = requestQueue.getSize()
        if (qn <= 0) return

        for (i in reqList.indices) {
            val (v, c) = reqList[i]
            var qidx = bestSeq[i]
            if (qidx < 0) qidx = 0
            if (qidx >= ratesCount) qidx = ratesCount - 1

            val brKbps = bitrates[qidx]
            val bytes = estimateChunkBytes(brKbps, chunkDurationS)

            var wrote = false
            for (k in 0 until qn) {
                val st = requestQueue.peekAt(k) ?: continue
                if (st.videoIndex == v && st.chunkIndex == c) {
                    st.duration = chunkDurationS
                    st.requestSize = bytes
                    st.repIndex = qidx
                    wrote = true
                    break
                }
            }

            if (traceEnabled && traceLevel >= 1) {
                tlog(
                    "writeback: (v=$v,c=$c) repIdx=$qidx br=${brKbps}kbps reqBytes=$bytes ${if (wrote) "OK" else "MISS"}"
                )
            }
        }
    }

    private fun findReqPos(reqList: List<VC>, v: Int, c: Int): Int {
        for (i in reqList.indices) {
            val it = reqList[i]
            if (it.videoIndex == v && it.chunkIndex == c) return i
        }
        return -1
    }

    // ============== bandwidth estimation ==============

    private fun estimateFixedBwMbps(useRobust: Boolean, minBw: Double): Double {
        if (tpLen <= 0) return max(minBw, 1e-9)

        val tailN = min(tpLen, min(mpcTpTail, tpLen))
        val hm = harmonicMeanTail(recentTpMbps, tpLen, tailN).let { if (it > 1e-9) it else 1e-9 }

        var bw = hm
        if (useRobust) {
            val mxErr = tailMaxError(recentErr, errLen, tailN)
            bw = bw / (1.0 + max(0.0, mxErr))
        }
        bw = max(bw, minBw)
        return max(bw, 1e-9)
    }

    private fun tailMaxError(err: DoubleArray, len: Int, lastN: Int): Double {
        if (len <= 0 || lastN <= 0) return 0.0
        val start = max(0, len - lastN)
        var mx = 0.0
        for (i in start until len) mx = max(mx, err[i])
        return mx
    }

    private fun harmonicMeanTail(x: DoubleArray, len: Int, lastN: Int): Double {
        if (len <= 0 || lastN <= 0) return 0.0
        val start = max(0, len - lastN)
        var s = 0.0
        var cnt = 0
        for (i in start until len) {
            val v = x[i]
            if (v > 0.0) {
                s += 1.0 / v
                cnt++
            }
        }
        if (cnt == 0 || s <= 0.0) return 0.0
        return cnt.toDouble() / s
    }

    private fun relativeError(prevEst: Double, meas: Double): Double {
        if (meas <= 1e-9) return 0.0
        var e = abs(prevEst - meas) / meas
        if (e < 0.0) e = 0.0
        if (e > 10.0) e = 10.0
        return e
    }

    // ============== window push (fixed) ==============

    private fun pushTp(v: Double) {
        val cap = recentTpMbps.size
        if (tpLen < cap) {
            recentTpMbps[tpLen] = v
            tpLen++
        } else {
            for (i in 0 until cap - 1) recentTpMbps[i] = recentTpMbps[i + 1]
            recentTpMbps[cap - 1] = v
        }
    }

    private fun pushErr(v: Double) {
        val cap = recentErr.size
        if (errLen < cap) {
            recentErr[errLen] = v
            errLen++
        } else {
            for (i in 0 until cap - 1) recentErr[i] = recentErr[i + 1]
            recentErr[cap - 1] = v
        }
    }

    // ============== math / size helpers ==============

    private fun estimateChunkBytes(brKbps: Int, chunkDurationS: Double): Long {
        if (brKbps <= 0 || chunkDurationS <= 0.0) return 0L
        val bytesD = (brKbps.toDouble() * 1000.0) * chunkDurationS / 8.0
        if (!(bytesD > 0.0)) return 0L
        val r = (bytesD + 0.5).toLong()
        return max(0L, r)
    }

    private fun bytesToMbps(bytes: Long, dlMs: Long): Double {
        val sec = dlMs.toDouble() / 1000.0
        if (sec <= 1e-9) return 0.0
        val mbit = (bytes.toDouble() * 8.0) / 1e6
        return mbit / sec
    }

    private fun powInt(a: Int, b: Int): Long {
        var r = 1L
        var i = 0
        while (i < b) {
            r *= a.toLong()
            i++
            if (r < 0) return Long.MAX_VALUE // overflow guard
        }
        return r
    }

    // ============== trace dump helpers ==============

    private fun dumpLadderKbps(ratesCount: Int): String {
        val n = min(ratesCount, bitrates.size)
        val sb = StringBuilder()
        for (i in 0 until n) {
            if (i > 0) sb.append(", ")
            sb.append(i).append(":").append(bitrates[i])
        }
        return sb.toString()
    }

    private fun dumpWin(arr: DoubleArray, len: Int): String {
        val n = min(len, arr.size)
        val sb = StringBuilder("[")
        for (i in 0 until n) {
            if (i > 0) sb.append(", ")
            sb.append(String.format("%.3f", arr[i]))
        }
        sb.append("]")
        return sb.toString()
    }

    private fun dumpPlaySeq(playSeq: List<PlayChunk>): String {
        val sb = StringBuilder()
        for (i in playSeq.indices) {
            val it = playSeq[i]
            if (i > 0) sb.append(" ")
            sb.append("(")
                .append(it.videoIndex).append(",").append(it.chunkIndex)
                .append(if (it.isDownloaded) ",D,rep=" + it.repIndex else ",P")
                .append(")")
        }
        return sb.toString()
    }

    private fun dumpReqList(reqList: List<VC>): String {
        val sb = StringBuilder()
        for (i in reqList.indices) {
            if (i > 0) sb.append(" ")
            sb.append("(").append(reqList[i].videoIndex).append(",").append(reqList[i].chunkIndex).append(")")
        }
        return sb.toString()
    }

    private fun dumpSeq(seq: IntArray): String {
        val sb = StringBuilder("[")
        for (i in seq.indices) {
            if (i > 0) sb.append(",")
            sb.append(seq[i])
        }
        sb.append("]")
        return sb.toString()
    }

    private fun dumpDoneTimes(tDone: DoubleArray): String {
        val sb = StringBuilder("[")
        for (i in tDone.indices) {
            if (i > 0) sb.append(", ")
            sb.append(String.format("%.3f", tDone[i]))
        }
        sb.append("]")
        return sb.toString()
    }

    private fun dumpBestMapping(reqList: List<VC>, bestSeq: IntArray, ratesCount: Int): String {
        val sb = StringBuilder()
        for (i in reqList.indices) {
            val vc = reqList[i]
            val q = bestSeq[i].coerceIn(0, max(0, ratesCount - 1))
            val br = bitrates[q]
            if (i > 0) sb.append(" | ")
            sb.append("(v=").append(vc.videoIndex).append(",c=").append(vc.chunkIndex)
                .append(")->q=").append(q).append(",").append(br).append("kbps")
        }
        return sb.toString()
    }

    // ============== logging ==============

    private fun tlog(msg: String) {
        if (!traceEnabled) return
        try {
            // 有些版本 XLogUtils 可能没有 i(TAG,msg)，你可按自己 SDK 改
            XLogUtils.info(TAG, msg)
        } catch (_: Throwable) {
            Log.i(TAG, msg)
        }
    }
}