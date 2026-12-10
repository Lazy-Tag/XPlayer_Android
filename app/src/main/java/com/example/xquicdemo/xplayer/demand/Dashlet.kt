package com.example.xquicdemo.xplayer.demand

import com.example.xquicdemo.xplayer.XPlayerRuntimeView
import com.example.xquicdemo.xplayer.network.RequestQueue
import com.example.xquicdemo.xplayer.network.RequestState
import com.example.xquicdemo.xplayer.video.VideoState
import kotlin.math.floor
import kotlin.math.max
import kotlin.math.min

/**
 * Kotlin port of dashlet demand:
 * - build start_pdf_first
 * - build candidates whose pen(F) > 1/mu, with reachability closure
 * - greedy order via marginal E_rebuf gain
 * - rebuild requestQueue
 *
 * ✅ 本次保证：
 *   1) 只考虑 currIndex 以及之后的视频（vid >= currIndex）
 *   2) rebuildRequestQueue() 结束时保证队头对应的视频不是 TRANSMITTING
 */
class Dashlet(
    private val mu: Double,              // rebuffer penalty
    private val horizonF: Double = 25.0,
    private val dt: Double = 0.05,
    private val maxGrid: Int = 512,
    private val maxCand: Int = 32
) {
    private fun clamp01(x: Double): Double = when {
        x < 0.0 -> 0.0
        x > 1.0 -> 1.0
        else -> x
    }

    private data class Grid(val dt: Double, val n: Int, val t: DoubleArray)

    private fun gridInit(F: Double): Grid {
        val n0 = floor(F / dt).toInt() + 1
        val n = min(max(n0, 2), maxGrid)
        val t = DoubleArray(n) { k -> k * dt }
        return Grid(dt = dt, n = n, t = t)
    }

    // survival_played = 1 - CDF
    private fun survivalPlayed(v: XPlayerRuntimeView.VideoView, tPlayed: Double): Double {
        val sm = v.switchModel ?: return 0.0
        val F = sm.cdf(tPlayed)
        return clamp01(1.0 - F)
    }

    private fun pdfFromCdf(v: XPlayerRuntimeView.VideoView, t: Double, dt: Double): Double {
        val sm = v.switchModel ?: return 0.0
        val F0 = sm.cdf(t)
        val F1 = sm.cdf(t + dt)
        val dF = max(0.0, F1 - F0)
        return dF / max(dt, 1e-12)
    }

    private fun buildKappaPdfUncond(grid: Grid, v: XPlayerRuntimeView.VideoView): DoubleArray {
        val out = DoubleArray(grid.n)
        val sm = v.switchModel ?: return out
        val totalLen = sm.totalLenS
        for (k in 0 until grid.n) {
            val t = grid.t[k]
            if (t >= totalLen) break
            out[k] = pdfFromCdf(v, t, grid.dt)
        }
        // tail mass dump
        val Fend = sm.cdf(max(0.0, totalLen - 1e-6))
        val tail = clamp01(1.0 - Fend)
        if (tail > 0.0) {
            val kTail = floor(min(totalLen, grid.t[grid.n - 1]) / grid.dt)
                .toInt().coerceIn(0, grid.n - 1)
            out[kTail] += tail / grid.dt
        }
        return out
    }

    private fun buildKappaPdfResidualCond(grid: Grid, v: XPlayerRuntimeView.VideoView, tauPlayed: Double): DoubleArray {
        val out = DoubleArray(grid.n)
        val sm = v.switchModel ?: return out
        val totalLen = sm.totalLenS

        val S_tau = survivalPlayed(v, tauPlayed)
        if (S_tau < 1e-12) return out

        for (k in 0 until grid.n) {
            val u = grid.t[k]
            val t = tauPlayed + u
            if (t >= totalLen) break
            val ft = pdfFromCdf(v, t, grid.dt)
            out[k] = ft / S_tau
        }

        val Fend = sm.cdf(max(0.0, totalLen - 1e-6))
        val tailUncond = clamp01(1.0 - Fend)
        val tailCond = tailUncond / S_tau
        if (tailCond > 0.0) {
            val uTail = max(0.0, totalLen - tauPlayed)
            val kTail = floor(min(uTail, grid.t[grid.n - 1]) / grid.dt)
                .toInt().coerceIn(0, grid.n - 1)
            out[kTail] += tailCond / grid.dt
        }
        return out
    }

    private fun convolve(grid: Grid, f: DoubleArray, g: DoubleArray): DoubleArray {
        val n = grid.n
        val h = DoubleArray(n)
        for (k in 0 until n) {
            var s = 0.0
            for (i in 0..k) s += f[i] * g[k - i]
            h[k] = s * grid.dt
        }
        return h
    }

    private data class ChunkPdf(
        val vid: Int,
        val chk: Int,                 // 0-based
        val g: DoubleArray,           // play-start pdf
        val massPref: DoubleArray,    // prefix ∫ g
        val momPref: DoubleArray      // prefix ∫ t g
    )

    private fun prefixBuild(grid: Grid, g: DoubleArray): Pair<DoubleArray, DoubleArray> {
        val n = grid.n
        val mass = DoubleArray(n)
        val mom = DoubleArray(n)
        var m = 0.0
        var s = 0.0
        for (k in 0 until n) {
            val t = grid.t[k]
            val gk = max(0.0, g[k])
            m += gk * grid.dt
            s += (t * gk) * grid.dt
            mass[k] = m
            mom[k] = s
        }
        return mass to mom
    }

    private fun prefixMass(grid: Grid, massPref: DoubleArray, x: Double): Double {
        if (x <= 0.0) return 0.0
        val k = floor(x / grid.dt).toInt()
        if (k < 0) return 0.0
        if (k >= grid.n) return massPref[grid.n - 1]
        return massPref[k]
    }

    private fun prefixMom(grid: Grid, momPref: DoubleArray, x: Double): Double {
        if (x <= 0.0) return 0.0
        val k = floor(x / grid.dt).toInt()
        if (k < 0) return 0.0
        if (k >= grid.n) return momPref[grid.n - 1]
        return momPref[k]
    }

    private fun ERebuf(grid: Grid, c: ChunkPdf, tf: Double): Double {
        val t = max(0.0, tf)
        val M = prefixMass(grid, c.massPref, t)
        val S = prefixMom(grid, c.momPref, t)
        val e = t * M - S
        return if (e > 0.0) e else 0.0
    }

    private fun downloadedCount(v: XPlayerRuntimeView.VideoView): Int {
        val r = v.transIndex
        return r.coerceIn(0, v.chunkCount)
    }

    /**
     * startPdfFirst[v]：该视频开始播放时刻的 pdf（相对 now=0）
     * ✅ 只对 curr..N-1 有意义；curr 之前全 0（自然不会被用到）
     */
    private fun buildStartPdfs(grid: Grid, player: XPlayerRuntimeView): Array<DoubleArray> {
        val N = player.videoSize
        val start = Array(N) { DoubleArray(grid.n) }

        val curr = player.currIndex
        if (curr !in 0 until N) return start

        // current start now = delta at 0
        start[curr][0] = 1.0 / grid.dt

        // residual watch pdf for current
        val v0 = player.videos[curr] ?: return start
        val tau = max(0.0, v0.wallTs)
        val fRes = buildKappaPdfResidualCond(grid, v0, tau)

        if (curr + 1 < N) {
            for (k in 0 until grid.n) start[curr + 1][k] = fRes[k]
        }

        for (v in curr + 2 until N) {
            val vPrev = player.videos[v - 1] ?: break
            val fKappa = buildKappaPdfUncond(grid, vPrev)
            val tmp = convolve(grid, start[v - 1], fKappa)
            for (k in 0 until grid.n) start[v][k] = tmp[k]
        }

        return start
    }

    private fun buildChunkPlayStartPdf(
        grid: Grid,
        player: XPlayerRuntimeView,
        vid: Int,
        chk0: Int,
        startPdfFirst: Array<DoubleArray>
    ): ChunkPdf {
        val g = DoubleArray(grid.n)
        val v = player.videos.getOrNull(vid) ?: run {
            val (mass, mom) = prefixBuild(grid, g)
            return ChunkPdf(vid, chk0, g, mass, mom)
        }

        val L = if (player.chunkDurationS > 1e-9) player.chunkDurationS else 1.0
        val shift = chk0.toDouble() * L  // played-axis chunk start

        if (vid == player.currIndex) {
            val tau = max(0.0, v.wallTs)
            val S_tau = survivalPlayed(v, tau)
            if (S_tau < 1e-12) {
                val (mass, mom) = prefixBuild(grid, g)
                return ChunkPdf(vid, chk0, g, mass, mom)
            }

            val tDet = max(0.0, shift - tau)

            val reach = if (shift <= tau + 1e-12) {
                1.0
            } else {
                val S_shift = survivalPlayed(v, shift)
                clamp01(S_shift / S_tau)
            }

            val k = floor(tDet / grid.dt).toInt().coerceIn(0, grid.n - 1)
            g[k] += reach / grid.dt
        } else {
            val reach = survivalPlayed(v, shift)
            for (k in 0 until grid.n) {
                val t = grid.t[k]
                val x = t - shift
                if (x < 0.0) continue
                val ix = floor(x / grid.dt).toInt()
                if (ix !in 0 until grid.n) continue
                g[k] = startPdfFirst[vid][ix] * reach
            }
        }

        val (mass, mom) = prefixBuild(grid, g)
        return ChunkPdf(vid, chk0, g, mass, mom)
    }

    /**
     * ✅ 候选只考虑 currIndex..N-1
     */
    private fun buildCandidates(
        grid: Grid,
        player: XPlayerRuntimeView,
        startPdfFirst: Array<DoubleArray>
    ): MutableList<ChunkPdf> {
        val curr = player.currIndex
        val thr = 1.0 / max(mu, 1e-6)

        val cands = ArrayList<ChunkPdf>(maxCand)

        fun exists(vid: Int, chk: Int): Boolean {
            for (c in cands) if (c.vid == vid && c.chk == chk) return true
            return false
        }

        if (curr !in 0 until player.videoSize) return cands

        for (v in curr until player.videoSize) {
            val vc = player.videos[v] ?: continue
            if (vc.state == VideoState.FINISH) continue

            val r = downloadedCount(vc)
            val next = r.coerceAtLeast(0)
            if (next >= vc.chunkCount) continue

            for (j in next until vc.chunkCount) {
                if (cands.size >= maxCand) return cands

                val tmp = buildChunkPlayStartPdf(grid, player, v, j, startPdfFirst)
                val penF = ERebuf(grid, tmp, horizonF)

                if (penF > thr) {
                    // reachability closure: include [next..j]
                    for (k in next..j) {
                        if (cands.size >= maxCand) return cands
                        if (exists(v, k)) continue
                        cands.add(buildChunkPlayStartPdf(grid, player, v, k, startPdfFirst))
                    }
                }
            }
        }

        return cands
    }

    private fun greedyOrder(grid: Grid, cands: List<ChunkPdf>): IntArray {
        if (cands.isEmpty()) return IntArray(0)
        val n = cands.size
        val slot = horizonF / n.toDouble()

        val sel = BooleanArray(n)
        val order = IntArray(n)
        var outN = 0

        for (s in 1..n) {
            val tI = s.toDouble() * slot
            val tIp1 = (s + 1).toDouble() * slot

            var best = -1
            var bestGain = -1.0

            for (u in 0 until n) {
                if (sel[u]) continue
                val c = cands[u]
                val gain = ERebuf(grid, c, tIp1) - ERebuf(grid, c, tI)
                if (gain > bestGain + 1e-12) {
                    bestGain = gain
                    best = u
                }
            }

            if (best < 0) break
            sel[best] = true
            order[outN++] = best
        }

        return order.copyOf(outN)
    }

    /**
     * ✅ rebuild requestQueue：
     * - 只 enqueue vid >= currIndex 的 chunk
     * - enqueue 后保证队头对应的视频不是 TRANSMITTING（swap 到 head）
     */
    fun rebuildRequestQueue(player: XPlayerRuntimeView, q: RequestQueue): Int {
        val curr = player.currIndex
        val N = player.videoSize

        q.clear()
        if (curr !in 0 until N) return 0

        val grid = gridInit(horizonF)
        val startPdf = buildStartPdfs(grid, player)
        val cands = buildCandidates(grid, player, startPdf)
        if (cands.isEmpty()) return 0

        val order = greedyOrder(grid, cands)

        var pushed = 0
        for (idx in order) {
            val c = cands[idx]

            // ✅ 强约束：只考虑 currIndex 以后的视频
            if (c.vid < curr) continue

            val vc = player.videos.getOrNull(c.vid) ?: continue
            if (vc.state == VideoState.FINISH) continue
            if (c.chk !in 0 until vc.chunkCount) continue

            val r = downloadedCount(vc)
            if (c.chk < r) continue // skip already downloaded

            val req = RequestState(
                videoIndex = c.vid,
                chunkIndex = c.chk,
                duration = player.chunkDurationS
            )
            if (q.enqueue(req)) pushed++ else break
        }

        // ===================== 保证队头视频不是 TRANSMITTING =====================
        val n = q.getSize()
        if (n > 0) {
            for (i in 0 until n) {
                val st = q.peekAt(i) ?: continue

                // 防御：队列里也不允许 currIndex 之前的视频
                if (st.videoIndex < curr) continue

                val vv = player.videos.getOrNull(st.videoIndex) ?: continue
                if (vv.state != VideoState.TRANSMITTING) {
                    if (i != 0) q.swapHeadWith(i)
                    break
                }
            }
        }
        // ======================================================================

        return pushed
    }
}