@file:Suppress("MemberVisibilityCanBePrivate", "unused")

package com.example.xquicdemo.xplayer.smdp

import com.example.xquicdemo.xplayer.video.SwitchModel
import com.example.xquicdemo.xplayer.video.VideoCtx
import com.example.xquicdemo.xplayer.video.VideoState
import kotlin.math.abs
import kotlin.math.ceil
import kotlin.math.max
import kotlin.math.min

/**
 * SMDP 带宽分配（K=2）—— Kotlin 版（可编译、可直接接入你现有 XPlayer/VideoCtx/RequestQueue 结构）
 *
 * 说明：
 * - 这是把你贴的 C 侧逻辑“结构化翻译”到 Kotlin：state/init -> one-step eval -> BB/grid search -> memo/cache
 * - Kotlin 侧没有完整 switch-model 的 CDF/Survival API，这里提供了一个 SwitchModelMath 适配层：
 *     - 默认 DeterministicSwitchModelMath：把 SwitchModel 当作“固定 tSwitch”阈值模型（足够让链路跑通）
 *     - 你之后如果补齐 SwitchModel 的 cdf/cond_survival/expect_interval，就替换 mathProvider 即可
 */
class SmdpBandwidthAllocator(
    /** 视频总数（= config.videoSize） */
    private val videoSize: Int,

    /** 当前正在播放/展示的 video index（= XPlayer.currIndex） */
    private val nowPlayingIndexProvider: () -> Int,

    /** 通过 vidx 拿到 VideoCtx（= videos[vidx]） */
    private val videoCtxProvider: (Int) -> VideoCtx?,

    /**
     * RequestQueue 快照提供器：返回“队列从 head 到 tail”的请求（videoIndex/chunkIndex/duration）
     * 你可以直接从 Kotlin RequestQueue 拷贝一份出来
     */
    private val requestQueueSnapshotProvider: () -> List<RequestState>,

    /**
     * inflight 提供器：返回最多 K=2 个正在传输的任务（与 C 侧 tx_vid[] 含义一致）
     * 你可以：
     * - 简化：返回当前 downloadingVideo/downloadingChunk（单 inflight）
     * - 或者：维护一个 inflight 列表（支持 maxInflight=2）
     */
    private val inflightProvider: () -> List<InflightTask>,

    /** ABR 梯子（kbps），比如 abr.bitrates[0..bitrateNums) */
    private val abrLadderKbpsProvider: () -> IntArray,

    /** chunkDurationS（秒） */
    private val chunkDurationSecProvider: () -> Double,

    /** SwitchModel 提供器（= videos[vidx]?.switchModel） */
    private val switchModelProvider: (Int) -> SwitchModel?,

    /** SwitchModel 数学适配（默认用阈值模型） */
    private val switchModelMathProvider: (SwitchModel?) -> SwitchModelMath = { sm ->
        DeterministicSwitchModelMath(sm)
    },

    /** 评分参数：与 XPlayer 常量对齐 */
    private val rebufPenalty: Double = 150.0,
    private val smoothPenalty: Double = 1.0,
) {

    // ---------------- config ----------------
    companion object {
        private const val K = 2

        private const val EPS = 1e-9
        private const val EPS_DEN = 1e-12

        private const val GRID_COARSE_N = 11
        private const val GRID_FINE_N = 21
        private const val GRID_REFINE_WINDOW = 1.0

        private const val ADAPT_SKIP_FINE_ABS = 0.50
        private const val ADAPT_SKIP_FINE_REL = 0.20
        private const val FINE_WIN_MIN_FRAC = 0.04
        private const val FINE_WIN_MAX_FRAC = 0.40

        private const val Mbps_TO_BPS = 1_000_000.0
        private const val BPS_TO_Mbps = 1.0 / 1_000_000.0

        // quantization
        private const val Q_WALL_S = 0.05
        private const val Q_BUFFER_S = 0.05
        private const val Q_DUR_S = 0.05
        private const val Q_BITS = 65536.0
        private const val Q_BPS = 100000.0

        private const val MEMO_CAP = 2048
        private const val MEMO_Q_PREFIX = 8

        private const val PROB_CACHE_CAP = 4096
    }

    // ---------------- data models ----------------

    data class RequestState(
        val videoIndex: Int,
        val chunkIndex: Int,
        val durationSec: Double,
    )

    data class InflightTask(
        val videoIndex: Int,
        val chunkIndex: Int,
        val repIndex: Int,
        val durationSec: Double,
        val remainBits: Double,
        val totalBits: Double,
        val bitrateMbps: Double,
    )

    private data class InflightSlot(
        var valid: Boolean = false,
        var videoIndex: Int = -1,
        var chunkIndex: Int = -1,
        var repIndex: Int = -1,
        var durationSec: Double = 0.0,
        var remainBits: Double = 0.0,
        var totalBits: Double = 0.0,
        var bitrateMbps: Double = 0.0,
    )

    private data class QueueSnapshot(
        val buf: Array<RequestState>,
        val used: BooleanArray,
        var pos: Int,
        val n: Int,
    )

    private data class SmdpState(
        var currVidx: Int = 0,
        val wallTs: DoubleArray = DoubleArray(0),
        val playedTs: DoubleArray = DoubleArray(0),
        val bufferSec: DoubleArray = DoubleArray(0),
        val lastRepIndex: IntArray = IntArray(0),
        val a: Array<InflightSlot> = Array(K) { InflightSlot() },
        var qsnap: QueueSnapshot? = null,
    )

    private data class Delta(
        var oldCurrVidx: Int = -1,
        var oldPos: Int = 0,

        var nVid: Int = 0,
        val vid: IntArray = IntArray(16),
        val oldWall: DoubleArray = DoubleArray(16),
        val oldPlayed: DoubleArray = DoubleArray(16),
        val oldBuf: DoubleArray = DoubleArray(16),
        val oldLastRep: IntArray = IntArray(16),

        val oldA: Array<InflightSlot> = Array(K) { InflightSlot() },

        var changedN: Int = 0,
        val changedIdx: IntArray = IntArray(256),
    )

    private data class StepEval(
        var tFinish: Double = Double.POSITIVE_INFINITY,
        var finSlot: Int = 0,

        var Psw: Double = 0.0,
        var A: Double = 0.0,
        var uBar: Double = 0.0,

        var EU: Double = 0.0,
        var EStall: Double = 0.0,
        var ETtff: Double = 0.0,
        var ERebuf: Double = 0.0,

        var ETotalBits: Double = 0.0,
        var EWasteBits: Double = 0.0,
        var wasteRate: Double = 0.0,

        var EQoe: Double = 0.0,
    )

    data class Value(
        val Q: Double,
        val D: Double,
        val W: Double,
        val score: Double,
    )

    data class AllocateResult(
        val ratios: DoubleArray, // size=videoSize, sum<=1 for tx vids
        val bestB1: Double,
        val value: Value,
    )

    // ---------------- SwitchModel math adapter ----------------

    interface SwitchModelMath {
        val totalLenSec: Double
        fun cdf(t: Double): Double
        fun condCdf(t: Double, ts: Double): Double
        fun condSurvival(t: Double, ts: Double): Double
        fun expectInterval(a: Double, b: Double): Double
    }

    /**
     * 默认：把 SwitchModel 当成“固定 tSwitch 阈值”的确定性模型
     * - 若你的 SwitchModel 里有 tSwitch(Double) 字段：t < tSwitch -> survival=1, else 0
     * - 没有就当作永不切（tSwitch=+inf）
     */
    private class DeterministicSwitchModelMath(private val sm: SwitchModel?) : SwitchModelMath {
        private val tSwitch: Double = run {
            if (sm == null) Double.POSITIVE_INFINITY
            else {
                // 兼容你现有反射 shouldSwitch/tSwitch 的写法
                try {
                    val f = sm::class.java.fields.firstOrNull { it.name == "tSwitch" }
                    (f?.get(sm) as? Double) ?: Double.POSITIVE_INFINITY
                } catch (_: Throwable) {
                    Double.POSITIVE_INFINITY
                }
            }
        }

        override val totalLenSec: Double
            get() = if (tSwitch.isFinite()) tSwitch else 3600.0

        override fun cdf(t: Double): Double = if (t >= tSwitch) 1.0 else 0.0

        override fun condCdf(t: Double, ts: Double): Double {
            if (t <= ts + 1e-12) return 0.0
            // deterministic: if already survived to ts, then switch occurs iff t >= tSwitch
            return if (t >= tSwitch) 1.0 else 0.0
        }

        override fun condSurvival(t: Double, ts: Double): Double {
            if (t <= ts + 1e-12) return 1.0
            return if (t < tSwitch) 1.0 else 0.0
        }

        override fun expectInterval(a: Double, b: Double): Double {
            val lo = max(0.0, a)
            val hi = max(lo, b)
            val end = min(hi, tSwitch)
            val start = min(lo, tSwitch)
            val v = end - start
            return if (v.isFinite() && v > 0.0) v else 0.0
        }
    }

    // ---------------- public API ----------------

    /**
     * 计算带宽比例 out_Bi（按 videoIndex 写入 ratio；其它为 0）
     *
     * @param totalBps 估计总带宽（bps）
     * @param horizon 规划步长（>=1）
     */
    fun allocate(totalBps: Double, horizon: Int): AllocateResult {
        val B = max(0.0, totalBps)
        val h = max(1, horizon)

        val tx = inflightProvider().take(K).filter { it.videoIndex in 0 until videoSize }
        val out = DoubleArray(videoSize) { 0.0 }

        if (tx.isEmpty() || B <= EPS) {
            return AllocateResult(out, bestB1 = 0.0, value = valueMake(0.0, 0.0, 0.0))
        }
        if (tx.size == 1) {
            out[tx[0].videoIndex] = 1.0
            return AllocateResult(out, bestB1 = B, value = valueMake(0.0, 0.0, 0.0))
        }

        val s = initStateFromProviders(B)
        val bb = BbCtx()
        var bestB1 = 0.0
        val v = optValueBb(s, B, h, outBestB1 = { bestB1 = it }, bb = bb)

        val ratio1 = if (B > EPS) clamp(bestB1, 0.0, B) / B else 0.5
        val ratio2 = 1.0 - ratio1

        // 写入对应 tx vids（保证与 tx 列表一致）
        val v0 = tx[0].videoIndex
        val v1 = tx[1].videoIndex
        out[v0] = ratio1
        out[v1] = ratio2

        return AllocateResult(out, bestB1, v)
    }

    // ---------------- ABR ladder helpers ----------------

    private fun abrLadderN(): Int = abrLadderKbpsProvider().size

    private fun ladderMbpsAt(idx: Int): Double {
        val ladder = abrLadderKbpsProvider()
        if (ladder.isEmpty()) return 0.0
        val i = idx.coerceIn(0, ladder.size - 1)
        return ladder[i].toDouble() / 1000.0
    }

    private fun abrUtil(mbps: Double): Double = mbps

    private fun abrUtilAt(idx: Int): Double = abrUtil(ladderMbpsAt(idx))

    private fun ladderNearestIndex(mbps: Double): Int {
        val ladder = abrLadderKbpsProvider()
        if (ladder.isEmpty()) return 0
        var best = 0
        var bestD = Double.POSITIVE_INFINITY
        for (i in ladder.indices) {
            val v = ladder[i].toDouble() / 1000.0
            val d = abs(mbps - v)
            if (d < bestD) {
                bestD = d
                best = i
            }
        }
        return best
    }

    /**
     * Kotlin 翻译版 xqc_abr_mpc_select_rep_index（两步 horizon=2 的枚举）
     */
    private fun abrMpcSelectRepIndex(
        bufSec: Double,
        durSec: Double,
        tpEstBps: Double,
        lastRepIndex: Int
    ): Int {
        val n = abrLadderN()
        if (n <= 0) return 0

        val dur = if (durSec > 1e-9) durSec else 1.0
        val tp = if (tpEstBps > 1e-6) tpEstBps else 1e-6

        var lasti = lastRepIndex
        if (lasti < 0 || lasti >= n) lasti = 0
        val lastU = abrUtilAt(lasti)

        var bestObj = -Double.MAX_VALUE
        var bestI0 = 0

        val buf0 = max(0.0, bufSec)

        for (i0 in 0 until n) {
            val r0 = ladderMbpsAt(i0)
            val u0 = abrUtilAt(i0)
            val size0Bits = r0 * Mbps_TO_BPS * dur
            val t0 = size0Bits / tp

            for (i1 in 0 until n) {
                val r1 = ladderMbpsAt(i1)
                val u1 = abrUtilAt(i1)

                var rebuf = 0.0
                var smooth = 0.0
                var util = 0.0
                var buf = buf0

                if (t0 > buf) rebuf += (t0 - buf)
                buf = (if (buf > t0) (buf - t0) else 0.0) + dur

                util += u0
                smooth += abs(u0 - lastU)

                val size1Bits = r1 * Mbps_TO_BPS * dur
                val t1 = size1Bits / tp
                if (t1 > buf) rebuf += (t1 - buf)
                buf = (if (buf > t1) (buf - t1) else 0.0) + dur

                util += u1
                smooth += abs(u1 - u0)

                val obj = util - rebufPenalty * rebuf - smoothPenalty * smooth
                if (obj > bestObj) {
                    bestObj = obj
                    bestI0 = i0
                }
            }
        }
        return bestI0
    }

    // ---------------- state init from KT XPlayer providers ----------------

    private fun initStateFromProviders(BTotal: Double): SmdpState {
        val s = SmdpState(
            currVidx = nowPlayingIndexProvider().coerceIn(0, max(0, videoSize - 1)),
            wallTs = DoubleArray(videoSize) { 0.0 },
            playedTs = DoubleArray(videoSize) { 0.0 },
            bufferSec = DoubleArray(videoSize) { 0.0 },
            lastRepIndex = IntArray(videoSize) { -1 },
            a = Array(K) { InflightSlot() },
            qsnap = null,
        )

        // 从 VideoCtx 填入 wall/played/buffer/lastRep
        for (i in 0 until videoSize) {
            val vc = videoCtxProvider(i)
            if (vc != null) {
                s.wallTs[i] = max(0.0, vc.wallTs)
                s.playedTs[i] = max(0.0, vc.playedTime)
                // 你的 Kotlin 里 bufferedTime 表示“估计 buffer remain”
                s.bufferSec[i] = max(0.0, vc.bufferedTime)
                s.lastRepIndex[i] = vc.lastRepIndex
            }
        }

        // 队列快照
        val q = requestQueueSnapshotProvider()
        val buf = q.take(256).toTypedArray()
        val used = BooleanArray(buf.size) { false }
        s.qsnap = QueueSnapshot(buf = buf, used = used, pos = 0, n = buf.size)

        // inflight（最多 K=2）
        val tx = inflightProvider().take(K)
        var m = 0
        for (t in tx) {
            if (m >= K) break
            val slot = s.a[m]
            slot.valid = true
            slot.videoIndex = t.videoIndex
            slot.chunkIndex = t.chunkIndex
            slot.repIndex = t.repIndex
            slot.durationSec = max(1e-9, t.durationSec)
            slot.remainBits = max(0.0, t.remainBits)
            slot.totalBits = max(slot.remainBits, max(0.0, t.totalBits))
            slot.bitrateMbps = max(0.0, t.bitrateMbps)
            m++
        }

        // 不足 K 用 queue 填
        while (m < K) {
            val d = Delta()
            d.oldPos = s.qsnap?.pos ?: 0
            fillSlotFromQueueDelta(s, m, BTotal, d)
            m++
            if (!s.a[m - 1].valid) break
        }

        return s
    }

    // ---------------- queue snapshot helpers ----------------

    private fun qsnapAdvancePos(qs: QueueSnapshot) {
        var p = qs.pos
        while (p < qs.n && qs.used[p]) p++
        qs.pos = p
    }

    private fun isVideoTransmittingExceptSlot(s: SmdpState, vidx: Int, exceptSlot: Int): Boolean {
        for (i in 0 until K) {
            if (i == exceptSlot) continue
            val a = s.a[i]
            if (a.valid && a.videoIndex == vidx) return true
        }
        return false
    }

    private fun deltaInit(d: Delta) {
        d.oldCurrVidx = -1
        d.oldPos = 0
        d.nVid = 0
        d.changedN = 0
        for (i in 0 until K) d.oldA[i] = InflightSlot()
    }

    private fun deltaHasVid(d: Delta, vid: Int): Boolean {
        for (i in 0 until d.nVid) if (d.vid[i] == vid) return true
        return false
    }

    private fun deltaSaveVid(d: Delta, s: SmdpState, vid: Int) {
        if (vid !in 0 until videoSize) return
        if (d.nVid >= d.vid.size) return
        if (deltaHasVid(d, vid)) return

        val k = d.nVid++
        d.vid[k] = vid
        d.oldWall[k] = s.wallTs[vid]
        d.oldPlayed[k] = s.playedTs[vid]
        d.oldBuf[k] = s.bufferSec[vid]
        d.oldLastRep[k] = s.lastRepIndex[vid]
    }

    private fun deltaMarkUsed(d: Delta, qs: QueueSnapshot, idx: Int) {
        if (idx !in 0 until qs.n) return
        if (qs.used[idx]) return
        qs.used[idx] = true
        if (d.changedN < d.changedIdx.size) d.changedIdx[d.changedN++] = idx
    }

    private fun deltaSaveSlots(d: Delta, s: SmdpState) {
        for (i in 0 until K) {
            val a = s.a[i]
            d.oldA[i] = a.copy()
        }
    }

    private fun undoDelta(s: SmdpState, d: Delta) {
        s.currVidx = d.oldCurrVidx

        for (i in 0 until d.nVid) {
            val vid = d.vid[i]
            if (vid !in 0 until videoSize) continue
            s.wallTs[vid] = d.oldWall[i]
            s.playedTs[vid] = d.oldPlayed[i]
            s.bufferSec[vid] = d.oldBuf[i]
            s.lastRepIndex[vid] = d.oldLastRep[i]
        }

        for (i in 0 until K) {
            s.a[i] = d.oldA[i].copy()
        }

        val qs = s.qsnap ?: return
        qs.pos = d.oldPos
        for (i in 0 until d.changedN) {
            val idx = d.changedIdx[i]
            if (idx in 0 until qs.n) qs.used[idx] = false
        }
        qsnapAdvancePos(qs)
    }

    private fun takeFirstNonConflictDelta(
        qs: QueueSnapshot,
        s: SmdpState,
        exceptSlot: Int,
        d: Delta
    ): RequestState? {
        qsnapAdvancePos(qs)
        if (qs.pos >= qs.n) return null

        for (r in qs.pos until qs.n) {
            if (qs.used[r]) continue
            val p = qs.buf[r]
            if (!(p.durationSec > 0.0)) continue
            if (isVideoTransmittingExceptSlot(s, p.videoIndex, exceptSlot)) continue

            deltaMarkUsed(d, qs, r)
            if (r == qs.pos) qsnapAdvancePos(qs)
            return p
        }
        return null
    }

    /**
     * Kotlin 版 fillSlotFromQueueDelta（对应你报错的 unresolved reference）
     */
    private fun fillSlotFromQueueDelta(
        s: SmdpState,
        slot: Int,
        BTotal: Double,
        d: Delta
    ) {
        val qs = s.qsnap ?: run {
            s.a[slot].valid = false
            return
        }

        while (true) {
            val req = takeFirstNonConflictDelta(qs, s, slot, d) ?: break

            val dur = if (req.durationSec > 1e-9) req.durationSec else 1.0
            val tpEst = if (BTotal > 0.0) BTotal else 1e-6

            val vid = req.videoIndex
            val bufForAbr = if (vid in 0 until videoSize) s.bufferSec[vid] else 0.0
            val lastRep = if (vid in 0 until videoSize) s.lastRepIndex[vid] else -1

            var chosen = abrMpcSelectRepIndex(bufForAbr, dur, tpEst, lastRep)
            val n = abrLadderN()
            if (chosen < 0) chosen = 0
            if (chosen >= n) chosen = n - 1

            val chosenMbps = ladderMbpsAt(chosen)
            val sizeBits = chosenMbps * Mbps_TO_BPS * dur

            val a = s.a[slot]
            a.valid = true
            a.videoIndex = vid
            a.chunkIndex = req.chunkIndex
            a.durationSec = dur

            a.repIndex = chosen
            a.bitrateMbps = chosenMbps

            a.totalBits = sizeBits
            a.remainBits = sizeBits
            return
        }

        // no task
        val a = s.a[slot]
        a.valid = false
        a.totalBits = 0.0
        a.remainBits = 0.0
        a.repIndex = -1
        a.bitrateMbps = 0.0
    }

    // ---------------- switch prefix cache ----------------

    private data class SwPrefixCache(
        var m: SwitchModelMath? = null,
        var ts: Double = 0.0,
        var Ttotal: Double = 0.0,
        var Fts: Double = 0.0,
        var S0: Double = 0.0,
        var uCap: Double = 0.0,
    )

    private fun swCacheBuild(c: SwPrefixCache, m: SwitchModelMath?, tsIn: Double, uNeed: Double): Boolean {
        c.m = m
        c.ts = tsIn
        if (m == null) return false

        val Ttotal = m.totalLenSec
        c.Ttotal = Ttotal
        if (!(Ttotal > 0.0)) return false

        var ts = tsIn
        if (ts < 0.0) ts = 0.0
        if (ts >= Ttotal) return false

        c.Fts = clamp(m.cdf(ts), 0.0, 1.0)
        c.S0 = 1.0 - c.Fts
        if (c.S0 < EPS_DEN) c.S0 = EPS_DEN

        val uCap = Ttotal - ts
        if (uCap <= 0.0) return false

        var need = uNeed
        if (need <= 0.0) need = uCap
        if (need > uCap) need = uCap
        c.uCap = need
        c.ts = ts
        return true
    }

    private fun swCacheQuery(c: SwPrefixCache, uMaxIn: Double): Triple<Double, Double, Double> {
        val m = c.m ?: return Triple(0.0, 0.0, 0.0)
        if (!(uMaxIn > 0.0)) return Triple(0.0, 0.0, 0.0)

        var uMax = uMaxIn
        if (uMax > c.uCap) uMax = c.uCap

        val ts = c.ts
        val t = ts + uMax

        val Psw = clamp(m.condCdf(t, ts), 0.0, 1.0)
        val Pgt = clamp(m.condSurvival(t, ts), 0.0, 1.0)

        var M = m.expectInterval(ts, t)
        if (!M.isFinite() || M < 0.0) M = 0.0
        if (M > uMax) M = uMax

        var A = M - uMax * Pgt
        if (A < 0.0) A = 0.0

        var uBar = 0.0
        if (Psw > 1e-12) {
            uBar = A / Psw
            if (uBar < 0.0) uBar = 0.0
            if (uBar > uMax) uBar = uMax
        }

        return Triple(Psw, A, uBar)
    }

    // ---------------- prob cache (ULong-safe) ----------------

    private data class ProbCacheEntry(
        var key: ULong = 0uL,
        var used: Boolean = false,
        var value: Float = 0f,
    )

    private val probCache: Array<ProbCacheEntry> = Array(PROB_CACHE_CAP) { ProbCacheEntry() }

    private fun probCacheGet(key: ULong): Double? {
        val idx0 = (key % PROB_CACHE_CAP.toULong()).toInt()
        for (step in 0 until PROB_CACHE_CAP) {
            val e = probCache[(idx0 + step) % PROB_CACHE_CAP]
            if (!e.used) return null
            if (e.key == key) return e.value.toDouble()
        }
        return null
    }

    private fun probCachePut(key: ULong, v0: Double) {
        val v = clamp(v0, 0.0, 1.0).toFloat()
        val idx0 = (key % PROB_CACHE_CAP.toULong()).toInt()
        for (step in 0 until PROB_CACHE_CAP) {
            val e = probCache[(idx0 + step) % PROB_CACHE_CAP]
            if (!e.used || e.key == key) {
                e.used = true
                e.key = key
                e.value = v
                return
            }
        }
        val e = probCache[idx0]
        e.used = true
        e.key = key
        e.value = v
    }

    // ---------------- hashing (ULong) ----------------

    private fun hashMixU64(h0: ULong, x0: ULong): ULong {
        var h = h0
        var x = x0
        x += 0x9e3779b97f4a7c15uL
        x = (x xor (x shr 30)) * 0xbf58476d1ce4e5b9uL
        x = (x xor (x shr 27)) * 0x94d049bb133111ebuL
        x = x xor (x shr 31)
        h = h xor (x + 0x9e3779b97f4a7c15uL + (h shl 6) + (h shr 2))
        return h
    }

    private fun qS(v: Double, step: Double): Int {
        if (!v.isFinite()) return 0
        val st = if (step <= 1e-12) 1e-3 else step
        return kotlin.math.round(v / st).toInt()
    }

    private fun qBits(vBits: Double, stepBits: Double): Long {
        if (!vBits.isFinite()) return 0L
        val st = if (stepBits <= 1.0) 1.0 else stepBits
        return kotlin.math.round(vBits / st).toLong()
    }

    private fun qBps(v: Double, step: Double): Long {
        if (!v.isFinite()) return 0L
        val st = if (step <= 1.0) 1.0 else step
        return kotlin.math.round(v / st).toLong()
    }

    private fun probKeySeen(vid: Int, chunk: Int, tsq: Int, durq: Int, currFlag: Int): ULong {
        var h = 0xfeedbeefcafebabeuL
        h = hashMixU64(h, vid.toUInt().toULong())
        h = hashMixU64(h, chunk.toUInt().toULong())
        h = hashMixU64(h, tsq.toUInt().toULong())
        h = hashMixU64(h, durq.toUInt().toULong())
        h = hashMixU64(h, currFlag.toUInt().toULong())
        return h
    }

    // ---------------- probabilities ----------------

    private fun probChunkSeenCached(s: SmdpState, vid: Int, chunkIndexIn: Int, durSecIn: Double): Double {
        if (vid !in 0 until videoSize) return 1.0
        val dur = if (durSecIn > 1e-9) durSecIn else 1.0
        val chunkIndex = max(1, chunkIndexIn)

        val sm = switchModelMathProvider(switchModelProvider(vid))
        val durq = qS(dur, Q_DUR_S)
        val curr = if (vid == s.currVidx) 1 else 0

        var ts = if (curr == 1) s.wallTs[vid] else 0.0
        if (ts < 0.0) ts = 0.0
        val tsq = qS(ts, Q_WALL_S)

        val key = probKeySeen(vid, chunkIndex, tsq, durq, curr)
        probCacheGet(key)?.let { return clamp(it, 0.0, 1.0) }

        val TStart = max(0.0, (chunkIndex - 1).toDouble() * dur)
        val p = if (curr == 0) {
            sm.condSurvival(TStart, 0.0)
        } else {
            if (TStart <= ts + 1e-12) 1.0 else sm.condSurvival(TStart, ts)
        }

        val pc = clamp(p, 0.0, 1.0)
        probCachePut(key, pc)
        return pc
    }

    private fun expectedChunkWatchFraction(s: SmdpState, vid: Int, chunkIndexIn: Int, durSecIn: Double): Double {
        if (vid !in 0 until videoSize) return 1.0
        val dur = if (durSecIn > 1e-9) durSecIn else 1.0
        val chunkIndex = max(1, chunkIndexIn)

        val sm = switchModelMathProvider(switchModelProvider(vid))

        val TStart = max(0.0, (chunkIndex - 1).toDouble() * dur)
        val TEnd = max(TStart, chunkIndex.toDouble() * dur)

        if (vid != s.currVidx) {
            val AEnd = sm.expectInterval(0.0, TEnd)
            val AStart = if (TStart > 0.0) sm.expectInterval(0.0, TStart) else 0.0
            var expSec = AEnd - AStart
            if (expSec < 0.0) expSec = 0.0
            if (expSec > dur) expSec = dur
            return clamp(expSec / dur, 0.0, 1.0)
        }

        var ts = s.wallTs[vid]
        if (ts < 0.0) ts = 0.0
        if (TEnd <= ts + 1e-12) return 0.0

        var lo = TStart
        if (lo < ts) lo = ts
        if (TEnd <= lo + 1e-12) return 0.0

        val pSurvLo = clamp(sm.condSurvival(lo, ts), 0.0, 1.0)

        var expGivenLo = sm.expectInterval(lo, TEnd)
        if (!expGivenLo.isFinite() || expGivenLo < 0.0) expGivenLo = 0.0
        val span = TEnd - lo
        if (expGivenLo > span) expGivenLo = span

        var expSec = pSurvLo * expGivenLo
        if (expSec < 0.0) expSec = 0.0
        if (expSec > dur) expSec = dur
        return clamp(expSec / dur, 0.0, 1.0)
    }

    private fun probChunkUsed(s: SmdpState, vid: Int, chunkIndexIn: Int, durSecIn: Double): Double {
        if (vid !in 0 until videoSize) return 1.0
        val dur = if (durSecIn > 1e-9) durSecIn else 1.0
        val chunkIndex = max(1, chunkIndexIn)

        val sm = switchModelMathProvider(switchModelProvider(vid))
        val TEnd = max(0.0, chunkIndex.toDouble() * dur)

        val p = if (vid != s.currVidx) {
            sm.condSurvival(TEnd, 0.0)
        } else {
            var ts = s.wallTs[vid]
            if (ts < 0.0) ts = 0.0
            if (TEnd <= ts + 1e-12) 1.0 else sm.condSurvival(TEnd, ts)
        }
        return clamp(p, 0.0, 1.0)
    }

    // ---------------- one step eval ----------------

    private fun evalOneStepStrictCached(
        s: SmdpState,
        swc: SwPrefixCache,
        BTotal: Double,
        B1In: Double,
        out: StepEval
    ) {
        // init
        out.tFinish = Double.POSITIVE_INFINITY
        out.finSlot = 0
        out.Psw = 0.0
        out.A = 0.0
        out.uBar = 0.0
        out.EU = 0.0
        out.EStall = 0.0
        out.ETtff = 0.0
        out.ERebuf = 0.0
        out.ETotalBits = 0.0
        out.EWasteBits = 0.0
        out.wasteRate = 0.0
        out.EQoe = 0.0

        val B = BTotal
        var B1 = clamp(B1In, 0.0, B)
        var B2 = B - B1

        val v0 = s.a[0].valid
        val v1 = s.a[1].valid
        if (v0 && !v1) { B1 = B; B2 = 0.0 }
        if (!v0 && v1) { B1 = 0.0; B2 = B }

        var t0 = Double.POSITIVE_INFINITY
        var t1 = Double.POSITIVE_INFINITY
        if (s.a[0].valid && B1 > EPS) t0 = s.a[0].remainBits / B1
        if (s.a[1].valid && B2 > EPS) t1 = s.a[1].remainBits / B2

        val tFin = min(t0, t1)
        val finSlot = if (t0 <= t1) 0 else 1
        out.tFinish = tFin
        out.finSlot = finSlot

        if (!tFin.isFinite() || tFin == Double.POSITIVE_INFINITY || tFin <= 0.0) return

        val cv = s.currVidx
        var b = if (cv in 0 until videoSize) s.bufferSec[cv] else 0.0
        if (b < 0.0) b = 0.0

        val (Psw, A, uBar) = swCacheQuery(swc, tFin)
        out.Psw = Psw
        out.A = A
        out.uBar = uBar

        // E[U] where U=min(switch, tFin)
        val EU = A + tFin * (1.0 - Psw)
        out.EU = EU

        // stall expectation
        var bb = b
        if (bb < 0.0) bb = 0.0

        val EStall = if (bb >= tFin - 1e-12) {
            0.0
        } else {
            var PswB = 0.0
            var AB = 0.0
            if (bb > 1e-12) {
                val (psw2, a2, _) = swCacheQuery(swc, bb)
                PswB = clamp(psw2, 0.0, 1.0)
                AB = max(0.0, a2)
            }
            var Pgt = 1.0 - Psw
            Pgt = clamp(Pgt, 0.0, 1.0)

            var estall = (A - AB) - bb * (Psw - PswB) + (tFin - bb) * Pgt
            if (!estall.isFinite() || estall < 0.0) estall = 0.0
            if (estall > EU) estall = EU
            estall
        }
        out.EStall = EStall

        val played0 = if (cv in 0 until videoSize) s.playedTs[cv] else 0.0
        if (played0 <= 1e-9 && b <= 1e-9) {
            out.ETtff = EStall
            out.ERebuf = 0.0
        } else {
            out.ETtff = 0.0
            out.ERebuf = EStall
        }

        val ETotalBits = B * EU
        var EWasteBits = 0.0

        // QoE
        var q = 0.0
        q -= rebufPenalty * (out.ETtff + out.ERebuf)

        val Bi = doubleArrayOf(B1, B2)

        for (i in 0 until K) {
            val a = s.a[i]
            if (!a.valid) continue

            val dlBits = Bi[i] * EU
            if (!(dlBits > 0.0)) continue

            var dur = a.durationSec
            if (dur <= 1e-9) dur = 1.0

            var bitrateBps = a.bitrateMbps * Mbps_TO_BPS
            if (bitrateBps <= 1e-6) bitrateBps = 1e-6

            // media seconds downloaded
            var mediaSec = dlBits / bitrateBps
            if (!mediaSec.isFinite() || mediaSec < 0.0) mediaSec = 0.0
            if (mediaSec > dur) mediaSec = dur

            // p_use
            val vid = a.videoIndex
            var pUse = 1.0
            if (vid in 0 until videoSize) {
                val TStart = max(0.0, (a.chunkIndex - 1).toDouble() * dur)
                val tUse = max(TStart, TStart + mediaSec)

                val sm = switchModelMathProvider(switchModelProvider(vid))
                if (vid != s.currVidx) {
                    pUse = sm.condSurvival(tUse, 0.0)
                } else {
                    var ts = s.wallTs[vid]
                    if (ts < 0.0) ts = 0.0
                    pUse = if (tUse <= ts + 1e-12) 1.0 else sm.condSurvival(tUse, ts)
                }
                pUse = clamp(pUse, 0.0, 1.0)
            }

            // waste
            val pFrac = expectedChunkWatchFraction(s, vid, a.chunkIndex, dur)
            val wasteI = max(0.0, (1.0 - pFrac) * dlBits)
            EWasteBits += wasteI

            // bitrate reward scaled by downloaded fraction
            var rep = a.repIndex
            val n = abrLadderN()
            if (rep < 0) rep = 0
            if (rep >= n) rep = n - 1

            val util = abrUtilAt(rep)
            var fracDl = if (dur > 1e-9) (mediaSec / dur) else 0.0
            fracDl = clamp(fracDl, 0.0, 1.0)

            q += pUse * fracDl * util
        }

        out.ETotalBits = ETotalBits
        out.EWasteBits = EWasteBits
        out.wasteRate = if (ETotalBits > EPS) EWasteBits / (ETotalBits + EPS) else 0.0
        out.EQoe = q
    }

    // ---------------- admission switch loss (smooth only) ----------------

    private fun isNewTask(before: InflightSlot, after: InflightSlot): Boolean {
        if (!after.valid) return false
        if (!before.valid) return true
        if (before.videoIndex != after.videoIndex) return true
        if (before.chunkIndex != after.chunkIndex) return true
        if (before.repIndex != after.repIndex) return true
        return false
    }

    private fun qoeAdmissionSwitchLossFromBefore(sAfter: SmdpState, beforeA: Array<InflightSlot>): Double {
        val n = abrLadderN()
        var sum = 0.0

        for (slot in 0 until K) {
            val b = beforeA[slot]
            val a = sAfter.a[slot]
            if (!isNewTask(b, a)) continue

            val vid = a.videoIndex
            var rep = a.repIndex
            if (rep < 0) rep = 0
            if (rep >= n) rep = n - 1

            val util = abrUtilAt(rep)
            var swPen = 0.0

            if (vid in 0 until videoSize) {
                val last = sAfter.lastRepIndex[vid]
                if (last in 0 until n) {
                    val du = abs(util - abrUtilAt(last))
                    swPen = smoothPenalty * du
                }
            }

            val pSeen = probChunkSeenCached(sAfter, vid, a.chunkIndex, a.durationSec)
            sum -= pSeen * swPen
        }

        return sum
    }

    // ---------------- terminal penalty ----------------

    private fun stateTfinUpperBound(s: SmdpState, BTotal: Double): Double {
        if (BTotal <= EPS) return 0.0
        var sum = 0.0
        var cnt = 0
        for (i in 0 until K) {
            if (s.a[i].valid) {
                sum += s.a[i].remainBits
                cnt++
            }
        }
        if (cnt == 0) return 0.0
        return sum / BTotal
    }

    private fun stateVideoRepMbpsOrDefault(s: SmdpState, vid: Int): Double {
        val n = abrLadderN()
        if (vid !in 0 until videoSize) return ladderMbpsAt(0)
        var rep = s.lastRepIndex[vid]
        if (rep < 0) rep = 0
        if (rep >= n) rep = n - 1
        return ladderMbpsAt(rep)
    }

    private fun terminalFutureUnplayedPenalty(s: SmdpState): Pair<Double, Double> {
        val cv = s.currVidx.coerceAtLeast(0)
        val dur = max(1e-9, chunkDurationSecProvider())

        var totalBits = 0.0
        var wasteBits = 0.0

        for (vid in (cv + 1) until videoSize) {
            val bufS = s.bufferSec[vid]
            if (!(bufS > EPS)) continue

            var nChunks = ceil(bufS / dur).toInt()
            if (nChunks < 1) nChunks = 1

            val pUseEnd = probChunkUsed(s, vid, nChunks, dur)

            val mbps = stateVideoRepMbpsOrDefault(s, vid)
            val bps = mbps * Mbps_TO_BPS

            val bits = bps * bufS
            if (!(bits > 0.0)) continue

            val waste = max(0.0, (1.0 - pUseEnd) * bits)
            totalBits += bits
            wasteBits += waste
        }
        return totalBits to wasteBits
    }

    // ---------------- Value / score ----------------

    private fun valueMake(Q: Double, D: Double, W: Double): Value {
        // 你可以在这里换成你论文里的 score 定义，例如：Q*(1-W/D) 等
        // 目前沿用 C 侧：score=Q - W/D 的某种形式
        val wasteRate = if (D > EPS) (W / (D + EPS)) else 0.0
        val score = Q - 1.0 * wasteRate
        return Value(Q = Q, D = D, W = W, score = score)
    }

    private class BbCtx {
        var bestScore: Double = -Double.MAX_VALUE
    }

    // ---------------- memo (ULong-safe key, open addressing) ----------------

    private data class MemoEntry(
        var used: Boolean = false,
        var key: ULong = 0uL,
        var horizon: Int = 0,
        var Bq: Long = 0L,
        var score: Double = 0.0,
        var bestB1: Double = 0.0,
        var Q: Double = 0.0,
        var D: Double = 0.0,
        var W: Double = 0.0,
    )

    private val memo: Array<MemoEntry> = Array(MEMO_CAP) { MemoEntry() }

    private fun collectVidsForKey(s: SmdpState): IntArray {
        val tmp = IntArray(16)
        var n = 0

        val cv = s.currVidx
        if (cv in 0 until videoSize) tmp[n++] = cv

        for (i in 0 until K) {
            val a = s.a[i]
            if (a.valid) {
                val v = a.videoIndex
                if (v in 0 until videoSize) tmp[n++] = v
            }
        }

        val qs = s.qsnap
        if (qs != null) {
            var cnt = 0
            for (i in qs.pos until qs.n) {
                if (cnt >= MEMO_Q_PREFIX) break
                if (qs.used[i]) continue
                val v = qs.buf[i].videoIndex
                if (v in 0 until videoSize) tmp[n++] = v
                cnt++
            }
        }

        val vids = IntArray(16)
        var w = 0
        for (i in 0 until n) {
            val v = tmp[i]
            var seen = false
            for (j in 0 until w) if (vids[j] == v) { seen = true; break }
            if (!seen) vids[w++] = v
            if (w >= vids.size) break
        }
        return vids.copyOf(w)
    }

    private fun stateHash64Light(s: SmdpState, horizon: Int, Bq: Long): ULong {
        var h = 0x123456789abcdef0uL

        h = hashMixU64(h, horizon.toUInt().toULong())
        h = hashMixU64(h, s.currVidx.toUInt().toULong())
        h = hashMixU64(h, Bq.toULong())

        for (i in 0 until K) {
            val a = s.a[i]
            h = hashMixU64(h, if (a.valid) 1uL else 0uL)
            if (a.valid) {
                h = hashMixU64(h, a.videoIndex.toUInt().toULong())
                h = hashMixU64(h, a.chunkIndex.toUInt().toULong())
                h = hashMixU64(h, a.repIndex.toUInt().toULong())
                h = hashMixU64(h, qBits(a.remainBits, Q_BITS).toULong())
                h = hashMixU64(h, qBits(a.totalBits, Q_BITS).toULong())
                h = hashMixU64(h, qS(a.durationSec, Q_DUR_S).toUInt().toULong())
            }
        }

        val qs = s.qsnap
        var cnt = 0
        if (qs != null) {
            for (i in qs.pos until qs.n) {
                if (cnt >= MEMO_Q_PREFIX) break
                if (qs.used[i]) continue
                val r = qs.buf[i]
                h = hashMixU64(h, r.videoIndex.toUInt().toULong())
                h = hashMixU64(h, r.chunkIndex.toUInt().toULong())
                h = hashMixU64(h, qS(r.durationSec, Q_DUR_S).toUInt().toULong())
                cnt++
            }
        }
        h = hashMixU64(h, cnt.toUInt().toULong())

        val vids = collectVidsForKey(s)
        h = hashMixU64(h, vids.size.toUInt().toULong())
        for (v in vids) {
            val wq = qS(s.wallTs[v], Q_WALL_S)
            val bq = qS(s.bufferSec[v], Q_BUFFER_S)
            val lr = s.lastRepIndex[v]
            h = hashMixU64(h, v.toUInt().toULong())
            h = hashMixU64(h, wq.toUInt().toULong())
            h = hashMixU64(h, bq.toUInt().toULong())
            h = hashMixU64(h, lr.toUInt().toULong())
        }
        return h
    }

    private fun memoGet(s: SmdpState, horizon: Int, B: Double): Pair<Value, Double>? {
        val Bq = qBps(B, Q_BPS)
        val key = stateHash64Light(s, horizon, Bq)

        val idx0 = (key % MEMO_CAP.toULong()).toInt()
        for (step in 0 until MEMO_CAP) {
            val e = memo[(idx0 + step) % MEMO_CAP]
            if (!e.used) return null
            if (e.key == key && e.horizon == horizon && e.Bq == Bq) {
                val v = Value(Q = e.Q, D = e.D, W = e.W, score = e.score)
                return v to e.bestB1
            }
        }
        return null
    }

    private fun memoPut(s: SmdpState, horizon: Int, B: Double, v: Value, bestB1: Double) {
        val Bq = qBps(B, Q_BPS)
        val key = stateHash64Light(s, horizon, Bq)

        val idx0 = (key % MEMO_CAP.toULong()).toInt()
        for (step in 0 until MEMO_CAP) {
            val e = memo[(idx0 + step) % MEMO_CAP]
            if (!e.used || e.key == key) {
                e.used = true
                e.key = key
                e.horizon = horizon
                e.Bq = Bq
                e.Q = v.Q
                e.D = v.D
                e.W = v.W
                e.score = v.score
                e.bestB1 = bestB1
                return
            }
        }
        val e = memo[idx0]
        e.used = true
        e.key = key
        e.horizon = horizon
        e.Bq = Bq
        e.Q = v.Q
        e.D = v.D
        e.W = v.W
        e.score = v.score
        e.bestB1 = bestB1
    }

    // ---------------- BB optimize ----------------

    private fun qoeStepUpperBound(): Double {
        val n = abrLadderN()
        val umax = abrUtilAt(max(0, n - 1))
        return umax * 4.0
    }

    private fun smdpValueGivenB1Bb(
        s: SmdpState,
        swc: SwPrefixCache,
        BTotal: Double,
        horizon: Int,
        B1: Double,
        bb: BbCtx?
    ): Value {
        val ev = StepEval()
        evalOneStepStrictCached(s, swc, BTotal, B1, ev)
        val base = valueMake(ev.EQoe, ev.ETotalBits, ev.EWasteBits)

        if (bb != null) {
            val ubQ = base.Q + (horizon - 1).toDouble() * qoeStepUpperBound()
            if (ubQ <= bb.bestScore) return base
        }

        if (horizon <= 1) {
            val (tpTotal, tpWaste) = terminalFutureUnplayedPenalty(s)
            val leaf = valueMake(base.Q, base.D + tpTotal, base.W + tpWaste)
            if (bb != null && leaf.score > bb.bestScore) bb.bestScore = leaf.score
            return leaf
        }

        if (!ev.tFinish.isFinite() || ev.tFinish == Double.POSITIVE_INFINITY || !(ev.tFinish > 0.0)) {
            if (bb != null && base.score > bb.bestScore) bb.bestScore = base.score
            return base
        }

        val B1c = clamp(B1, 0.0, BTotal)
        val B2c = BTotal - B1c

        val wFin = 1.0 - ev.Psw
        val wSw = ev.Psw

        var vFin = valueMake(0.0, 0.0, 0.0)
        var vSw = valueMake(0.0, 0.0, 0.0)

        var addQFin = 0.0
        var addQSw = 0.0

        if (wFin > 1e-12) {
            val d = Delta()
            applyFinishDelta(s, ev.tFinish, B1c, B2c, ev.finSlot, BTotal, d)
            addQFin = qoeAdmissionSwitchLossFromBefore(s, d.oldA)
            vFin = optValueBb(s, BTotal, horizon - 1, outBestB1 = null, bb = bb)
            undoDelta(s, d)
        }

        if (wSw > 1e-12 && ev.uBar > 1e-9) {
            val d = Delta()
            applySwitchDelta(s, ev.uBar, B1c, B2c, BTotal, d)
            addQSw = qoeAdmissionSwitchLossFromBefore(s, d.oldA)
            vSw = optValueBb(s, BTotal, horizon - 1, outBestB1 = null, bb = bb)
            undoDelta(s, d)
        }

        val Q = ev.EQoe + (wFin * (addQFin + vFin.Q) + wSw * (addQSw + vSw.Q))
        val D = ev.ETotalBits + (wFin * vFin.D + wSw * vSw.D)
        val W = ev.EWasteBits + (wFin * vFin.W + wSw * vSw.W)

        val tot = valueMake(Q, D, W)
        if (bb != null && tot.score > bb.bestScore) bb.bestScore = tot.score
        return tot
    }

    private fun optValueBb(
        s: SmdpState,
        BTotal: Double,
        horizon: Int,
        outBestB1: ((Double) -> Unit)?,
        bb: BbCtx?
    ): Value {
        memoGet(s, horizon, BTotal)?.let { (v, b1) ->
            outBestB1?.invoke(b1)
            if (bb != null && v.score > bb.bestScore) bb.bestScore = v.score
            return v
        }

        val swc = SwPrefixCache()
        val smMath = switchModelMathProvider(switchModelProvider(s.currVidx))
        val ts = if (s.currVidx in 0 until videoSize) max(0.0, s.wallTs[s.currVidx]) else 0.0
        var uNeed = stateTfinUpperBound(s, BTotal)
        if (uNeed <= 0.0) uNeed = 1.0
        swCacheBuild(swc, smMath, ts, uNeed)

        var bestB1 = 0.0
        val v = gridMaximizeB1Bb(s, swc, BTotal, horizon, outBestB1 = { bestB1 = it }, bb = bb)

        memoPut(s, horizon, BTotal, v, bestB1)
        outBestB1?.invoke(bestB1)
        return v
    }

    private fun gridMaximizeB1Bb(
        s: SmdpState,
        swc: SwPrefixCache,
        BTotal: Double,
        horizon: Int,
        outBestB1: (Double) -> Unit,
        bb: BbCtx?
    ): Value {
        val lo = 0.0
        val hi = BTotal

        val v0 = s.a[0].valid
        val v1 = s.a[1].valid

        if (v0 && !v1) {
            outBestB1(BTotal)
            return smdpValueGivenB1Bb(s, swc, BTotal, horizon, BTotal, bb)
        }
        if (!v0 && v1) {
            outBestB1(0.0)
            return smdpValueGivenB1Bb(s, swc, BTotal, horizon, 0.0, bb)
        }
        if (BTotal <= EPS) {
            outBestB1(0.0)
            return smdpValueGivenB1Bb(s, swc, BTotal, horizon, 0.0, bb)
        }

        var bestB1 = 0.0
        var bestV = valueMake(-Double.MAX_VALUE, 1.0, 0.0)
        var secondV = valueMake(-Double.MAX_VALUE, 1.0, 0.0)

        val seenQ = LongArray(256)
        var nSeen = 0

        fun seen(b1q: Long): Boolean {
            for (i in 0 until nSeen) if (seenQ[i] == b1q) return true
            return false
        }

        val Nc = max(2, GRID_COARSE_N)
        for (i in 0..Nc) {
            val b1 = linspacePoint(lo, hi, i, Nc)
            val q = qBps(b1, Q_BPS)
            if (seen(q)) continue
            if (nSeen < seenQ.size) seenQ[nSeen++] = q

            val v = smdpValueGivenB1Bb(s, swc, BTotal, horizon, b1, bb)
            if (v.score > bestV.score) {
                secondV = bestV
                bestV = v
                bestB1 = b1
            } else if (v.score > secondV.score) {
                secondV = v
            }
        }

        val gap = bestV.score - secondV.score
        val rel = if (abs(bestV.score) > 1e-9) (gap / (abs(bestV.score) + 1e-9)) else gap

        var doFine = true
        if (gap >= ADAPT_SKIP_FINE_ABS) doFine = false
        if (rel >= ADAPT_SKIP_FINE_REL) doFine = false

        if (!doFine) {
            outBestB1(bestB1)
            return bestV
        }

        val Nf = max(2, GRID_FINE_N)
        val baseFrac = 1.0 / Nc.toDouble()
        var shrink = 1.0
        if (rel > 0.0) shrink = 1.0 / (1.0 + 5.0 * rel)

        var winFrac = baseFrac * GRID_REFINE_WINDOW * shrink
        if (winFrac < FINE_WIN_MIN_FRAC) winFrac = FINE_WIN_MIN_FRAC
        if (winFrac > FINE_WIN_MAX_FRAC) winFrac = FINE_WIN_MAX_FRAC

        val win = BTotal * winFrac
        val rlo = max(0.0, bestB1 - win)
        val rhi = min(BTotal, bestB1 + win)

        for (i in 0..Nf) {
            val b1 = linspacePoint(rlo, rhi, i, Nf)
            val q = qBps(b1, Q_BPS)
            if (seen(q)) continue
            if (nSeen < seenQ.size) seenQ[nSeen++] = q

            val v = smdpValueGivenB1Bb(s, swc, BTotal, horizon, b1, bb)
            if (v.score > bestV.score) {
                bestV = v
                bestB1 = b1
            }
        }

        outBestB1(bestB1)
        return bestV
    }

    // ---------------- event transitions (delta apply) ----------------

    private fun qsnapPurgeVideoDelta(qs: QueueSnapshot, vidx: Int, d: Delta) {
        if (vidx < 0) return
        for (i in 0 until qs.n) {
            if (qs.used[i]) continue
            if (qs.buf[i].videoIndex == vidx) {
                deltaMarkUsed(d, qs, i)
            }
        }
        qsnapAdvancePos(qs)
    }

    private fun applyFinishDelta(
        s: SmdpState,
        dtWall: Double,
        B1: Double,
        B2: Double,
        finishedSlot: Int,
        BTotal: Double,
        d: Delta
    ) {
        deltaInit(d)
        d.oldCurrVidx = s.currVidx
        d.oldPos = s.qsnap?.pos ?: 0
        deltaSaveSlots(d, s)

        val cv = s.currVidx
        if (cv in 0 until videoSize) {
            deltaSaveVid(d, s, cv)
            if (dtWall > 0.0) s.wallTs[cv] += dtWall
            val b = s.bufferSec[cv]
            val advPlay = max(0.0, min(dtWall, b))
            s.playedTs[cv] += advPlay
            s.bufferSec[cv] = pos(b - dtWall)
        }

        if (s.a[0].valid) s.a[0].remainBits = pos(s.a[0].remainBits - B1 * dtWall)
        if (s.a[1].valid) s.a[1].remainBits = pos(s.a[1].remainBits - B2 * dtWall)

        var finVid = -1
        var finDur = 0.0
        var finRep = -1
        if (finishedSlot in 0 until K && s.a[finishedSlot].valid) {
            finVid = s.a[finishedSlot].videoIndex
            finDur = s.a[finishedSlot].durationSec
            finRep = s.a[finishedSlot].repIndex
        }

        if (finishedSlot in 0 until K) {
            val a = s.a[finishedSlot]
            a.remainBits = 0.0
            a.valid = false
            a.repIndex = -1
            a.bitrateMbps = 0.0
            a.totalBits = 0.0
        }

        if (finVid in 0 until videoSize && finDur > 0.0) {
            deltaSaveVid(d, s, finVid)
            s.bufferSec[finVid] += finDur
            s.lastRepIndex[finVid] = finRep
        }

        if (finishedSlot in 0 until K) {
            fillSlotFromQueueDelta(s, finishedSlot, BTotal, d)
        }
    }

    private fun applySwitchDelta(
        s: SmdpState,
        dtWall: Double,
        B1: Double,
        B2: Double,
        BTotal: Double,
        d: Delta
    ) {
        deltaInit(d)
        d.oldCurrVidx = s.currVidx
        d.oldPos = s.qsnap?.pos ?: 0
        deltaSaveSlots(d, s)

        val oldVid = s.currVidx

        if (oldVid in 0 until videoSize) {
            deltaSaveVid(d, s, oldVid)
            if (dtWall > 0.0) s.wallTs[oldVid] += dtWall

            val b = s.bufferSec[oldVid]
            val advPlay = max(0.0, min(dtWall, b))
            s.playedTs[oldVid] += advPlay
            s.bufferSec[oldVid] = pos(b - dtWall)
        }

        if (s.a[0].valid) s.a[0].remainBits = pos(s.a[0].remainBits - B1 * dtWall)
        if (s.a[1].valid) s.a[1].remainBits = pos(s.a[1].remainBits - B2 * dtWall)

        s.currVidx = min(videoSize - 1, oldVid + 1)

        if (oldVid in 0 until videoSize) {
            s.bufferSec[oldVid] = 0.0
            s.playedTs[oldVid] = 0.0
            s.wallTs[oldVid] = 0.0
        }
        if (s.currVidx in 0 until videoSize) {
            deltaSaveVid(d, s, s.currVidx)
            s.playedTs[s.currVidx] = 0.0
            s.wallTs[s.currVidx] = 0.0
        }

        val qs = s.qsnap
        if (qs != null) qsnapPurgeVideoDelta(qs, oldVid, d)

        for (i in 0 until K) {
            val a = s.a[i]
            if (a.valid && a.videoIndex == oldVid) {
                a.valid = false
                a.remainBits = 0.0
                a.totalBits = 0.0
                a.repIndex = -1
                a.bitrateMbps = 0.0
            }
        }

        for (i in 0 until K) {
            if (!s.a[i].valid) fillSlotFromQueueDelta(s, i, BTotal, d)
        }
    }

    // ---------------- utils ----------------

    private fun clamp(x: Double, lo: Double, hi: Double): Double {
        if (x < lo) return lo
        if (x > hi) return hi
        return x
    }

    private fun pos(x: Double): Double = if (x > 0.0) x else 0.0

    private fun linspacePoint(lo: Double, hi: Double, i: Int, n: Int): Double {
        if (n <= 0) return lo
        if (i <= 0) return lo
        if (i >= n) return hi
        return lo + (hi - lo) * (i.toDouble() / n.toDouble())
    }
}

/**
 * 一个很常用的 inflight 构造器：从你 Kotlin 的 VideoCtx + 当前下载进度构造 InflightTask。
 * 你可以不使用，自己在 XPlayer 里实现 inflightProvider()。
 */
object InflightBuilders {
    /**
     * 适配你现在的 Kotlin XPlayer：用 (videoIndex, chunkIndex, repIndex, requestSize, recvSize, chunkDur, abrLadder) 构造任务
     */
    fun fromProgress(
        videoIndex: Int,
        chunkIndex: Int,
        repIndex: Int,
        requestSizeBytes: Long,
        recvBytes: Long,
        chunkDurationSec: Double,
        abrLadderKbps: IntArray,
    ): SmdpBandwidthAllocator.InflightTask {
        val dur = max(1e-9, chunkDurationSec)
        val reqBits = 8.0 * max(0L, requestSizeBytes).toDouble()
        val recvBits = 8.0 * max(0L, recvBytes).toDouble()
        val remainBits = max(0.0, reqBits - recvBits)
        val totalBits = max(reqBits, remainBits)

        val rep = repIndex.coerceIn(0, max(0, abrLadderKbps.size - 1))
        val mbps = abrLadderKbps.getOrElse(rep) { 0 }.toDouble() / 1000.0

        return SmdpBandwidthAllocator.InflightTask(
            videoIndex = videoIndex,
            chunkIndex = chunkIndex,
            repIndex = rep,
            durationSec = dur,
            remainBits = remainBits,
            totalBits = totalBits,
            bitrateMbps = mbps
        )
    }
}

/**
 * 辅助：把你 Kotlin 的 VideoState 统一到 “是否 transmitting”
 */
fun VideoState.isTransmitting(): Boolean = (this == VideoState.TRANSMITTING)

/**
 * 辅助：从 VideoCtx 粗略判断 inflight（如果你没有 inflight 列表，就用这个简化版本）
 */
fun buildSingleInflightFromXPlayerLike(
    downloadingVideo: Int,
    downloadingChunk: Int,
    downloadingRep: Int,
    chunkRequestSizeBytes: Long,
    chunkRecvBytes: Long,
    chunkDurationSec: Double,
    abrLadderKbps: IntArray
): List<SmdpBandwidthAllocator.InflightTask> {
    if (downloadingVideo < 0 || downloadingChunk < 0) return emptyList()
    return listOf(
        InflightBuilders.fromProgress(
            videoIndex = downloadingVideo,
            chunkIndex = downloadingChunk,
            repIndex = max(0, downloadingRep),
            requestSizeBytes = chunkRequestSizeBytes,
            recvBytes = chunkRecvBytes,
            chunkDurationSec = chunkDurationSec,
            abrLadderKbps = abrLadderKbps
        )
    )
}
