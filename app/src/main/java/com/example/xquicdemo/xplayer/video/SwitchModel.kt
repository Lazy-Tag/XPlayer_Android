package com.example.xquicdemo.xplayer.video

import android.content.Context
import android.util.Log
import java.io.BufferedReader
import java.io.InputStreamReader
import kotlin.math.ceil
import kotlin.math.floor
import kotlin.math.max
import kotlin.math.min
import kotlin.random.Random

/**
 * Assets-only SwitchModel + Grid Cache (space-for-time acceleration).
 *
 * File format:
 *   line1: total_len_s
 *   line2..: "t" or "t count"
 *
 * Read path:
 *   assets/<dirName>/video_*.txt
 *
 * Acceleration:
 *   Build grid cache:
 *     - gridCdf[i] = F(i*dt)
 *     - gridIntSurv[i] = ∫0^{i*dt} S(u) du   where S(t)=1-F(t)
 *
 * Then:
 *   - cdf(t) becomes O(1) with linear interpolation on grid
 *   - expectInterval(t0, L) becomes O(1)
 */
class SwitchModel(
    private val ctx: Context,
    seed: Int,
    private val dirName: String = DEFAULT_DIR_NAME, // under assets/
    private val dt: Double = DEFAULT_DT,            // grid step in seconds
) {
    companion object {
        private const val TAG = "SwitchModel"
        const val DEFAULT_DIR_NAME = "switch_models"

        // Match your C default vibe (XQC_CDF_DT fallback ~0.05)
        const val DEFAULT_DT = 0.05

        private const val EPS = 1e-12
    }

    private fun clip01(x: Double): Double = when {
        x < 0.0 -> 0.0
        x > 1.0 -> 1.0
        else -> x
    }

    private val rnd = Random(if (seed == 0) 1 else seed)

    private var loadedFile: String? = null
    var totalLenS: Double = 0.0
        private set

    // exact samples (merged)
    private var times: DoubleArray = doubleArrayOf()
    private var prefix: LongArray = longArrayOf()
    private var totalCount: Long = 0

    private var tSwitch: Double = 0.0

    // ----------------- grid cache (space-for-time) -----------------
    private var gridDt: Double = 0.0
    private var gridN: Int = 0                 // number of grid points (nbin+1)
    private var gridCdf: DoubleArray? = null   // size = gridN
    private var gridIntSurv: DoubleArray? = null // size = gridN

    fun getLoadedFile(): String? = loadedFile
    fun getSwitchTime(): Double = tSwitch

    /** First-time load: pick a random video_*.txt and load it, then sample switch time. */
    fun loadAndSample(): Boolean {
        val files = listVideoFiles()
        if (files.isEmpty()) {
            Log.e(TAG, "No video_*.txt found under assets/${dirName.trim('/')}")
            return false
        }

        val picked = files[rnd.nextInt(files.size)]
        if (!loadOneFile(picked)) return false

        sampleSwitchTime()
        logBriefDistribution()
        return true
    }

    /** Same semantics as C: rebuild = only resample switch time. */
    fun rebuild(): Boolean {
        if (totalLenS <= 0.0) return false
        sampleSwitchTime()
        return true
    }

    fun shouldSwitch(tVideo: Double): Boolean = tVideo >= tSwitch

    // ============================================================
    // CDF / Conditional / Expectation  (fast path via grid cache)
    // ============================================================

    /** CDF(t) = P(Tswitch <= t) */
    fun cdf(t: Double): Double {
        val T = totalLenS
        if (T <= 0.0) return 0.0
        if (t <= 0.0) return 0.0
        if (t >= T) return 1.0

        // Fast path O(1)
        val gc = gridCdf
        if (gc != null && gridN >= 2 && gridDt > 0.0) {
            return clip01(gridCdfInterp(t))
        }

        // Fallback exact O(log n)
        return clip01(cdfExactBs(t))
    }

    /** Conditional CDF: (F(t)-F(t0)) / (1-F(t0)) */
    fun condCdf(t: Double, t0: Double): Double {
        val T = totalLenS
        if (T <= 0.0) return 0.0

        val ts = t0.coerceIn(0.0, T)
        if (t <= ts) return 0.0

        val Ft = cdf(t)
        if (ts <= 0.0) return Ft

        val Fs = cdf(ts)
        if (Fs >= 1.0 - EPS) return 1.0

        val denom = 1.0 - Fs
        if (denom <= EPS) return 1.0

        return clip01((Ft - Fs) / denom)
    }

    fun condSurvival(t: Double, t0: Double): Double = 1.0 - condCdf(t, t0)

    /**
     * Expected interval length on [t0, L] under conditional survival:
     *   ans = (I(L) - I(t0)) / S(t0)
     * where I(x) = ∫0^x S(u) du, S(t)=1-F(t).
     *
     * Fast path O(1) if grid cache exists.
     */
    fun expectInterval(t0: Double, L: Double): Double {
        val T = totalLenS
        if (T <= 0.0) return 0.0

        val tStart = t0.coerceIn(0.0, T)
        val tEnd = L.coerceIn(0.0, T)
        if (tEnd <= tStart) return 0.0

        val gc = gridCdf
        val gi = gridIntSurv
        if (gc != null && gi != null && gridN >= 2 && gridDt > 0.0) {
            val Ft0 = gridCdfInterp(tStart)
            val S0 = 1.0 - Ft0
            if (S0 <= EPS) return 0.0

            val IL = gridIntSurvInterp(tEnd)
            val It0 = gridIntSurvInterp(tStart)
            val numer = max(0.0, IL - It0)
            return numer / S0
        }

        // Fallback (slow) numeric integration if no cache
        val F_t0 = cdf(tStart)
        val denom = 1.0 - F_t0
        if (denom <= EPS) return 0.0

        val dtBase = if (dt > 1e-9) dt else 0.05
        var acc = 0.0
        var x = tStart
        while (x < tEnd) {
            var h = dtBase
            if (x + h > tEnd) h = tEnd - x

            val mid = x + 0.5 * h
            val Fmid = cdf(mid)
            val Smid = 1.0 - Fmid

            acc += (Smid / denom) * h
            x += h
        }
        return acc
    }

    // ============================================================
    // Internal: assets-only I/O & parsing
    // ============================================================

    private fun listVideoFiles(): List<String> {
        val base = dirName.trim('/')
        val all = try {
            ctx.assets.list(base)?.toList().orEmpty()
        } catch (_: Throwable) {
            emptyList()
        }

        return all
            .filter { it.startsWith("video_") && it.endsWith(".txt") }
            .map { "$base/$it" } // asset path used in assets.open()
    }

    private fun openBufferedReader(assetPath: String): BufferedReader {
        return BufferedReader(InputStreamReader(ctx.assets.open(assetPath)))
    }

    private fun freeGrid() {
        gridCdf = null
        gridIntSurv = null
        gridN = 0
        gridDt = 0.0
    }

    private fun loadOneFile(assetPath: String): Boolean {
        try {
            openBufferedReader(assetPath).use { br ->
                val first = br.readLine() ?: return false
                val total = first.trim().toDoubleOrNull() ?: return false
                if (total <= 0.0) return false

                val pairs = ArrayList<Pair<Double, Long>>() // (t, count)
                while (true) {
                    val line = br.readLine() ?: break
                    val s = line.trim()
                    if (s.isEmpty() || s.startsWith("#")) continue

                    val parts = s.split(Regex("\\s+"))
                    val t = parts.getOrNull(0)?.toDoubleOrNull() ?: continue
                    if (t < 0.0 || t >= total) continue

                    val cnt = if (parts.size >= 2) parts[1].toLongOrNull() ?: 1L else 1L
                    if (cnt <= 0) continue

                    pairs.add(t to cnt)
                }

                totalLenS = total
                loadedFile = assetPath

                // allow empty data lines: "always watch full"
                if (pairs.isEmpty()) {
                    times = doubleArrayOf()
                    prefix = longArrayOf()
                    totalCount = 0L
                    tSwitch = totalLenS

                    // still build grid cache (no-sample semantics)
                    buildGridCache()
                    return true
                }

                pairs.sortBy { it.first }

                val mergedT = ArrayList<Double>()
                val mergedC = ArrayList<Long>()

                var i = 0
                while (i < pairs.size) {
                    val t0 = pairs[i].first
                    var sum = 0L
                    var j = i
                    while (j < pairs.size && pairs[j].first == t0) {
                        sum += pairs[j].second
                        j++
                    }
                    mergedT.add(t0)
                    mergedC.add(sum)
                    i = j
                }

                times = DoubleArray(mergedT.size) { k -> mergedT[k] }
                prefix = LongArray(mergedC.size)

                var acc = 0L
                for (k in mergedC.indices) {
                    acc += max(1L, mergedC[k])
                    prefix[k] = acc
                }
                totalCount = acc

                // build O(1) caches
                buildGridCache()
                return true
            }
        } catch (e: Throwable) {
            Log.e(TAG, "loadOneFile failed: $assetPath, err=${e.message}", e)
            return false
        }
    }

    // ============================================================
    // Sampling (same logic as your old Kotlin; O(log n))
    // ============================================================

    private fun sampleSwitchTime() {
        if (totalLenS <= 0.0) {
            tSwitch = 0.0
            return
        }
        if (times.isEmpty() || totalCount <= 0L) {
            tSwitch = totalLenS
            return
        }

        // [0, totalCount)
        val r = (rnd.nextLong().ushr(1) % totalCount)

        // lower_bound(prefix > r)
        var lo = 0
        var hi = prefix.size
        while (lo < hi) {
            val mid = lo + (hi - lo) / 2
            if (prefix[mid] > r) hi = mid else lo = mid + 1
        }

        var idx = lo
        if (idx < 0) idx = 0
        if (idx >= times.size) idx = times.size - 1

        tSwitch = times[idx].coerceIn(0.0, totalLenS)
    }

    // ============================================================
    // Exact CDF via binary search (fallback / verification)
    // ============================================================

    private fun cdfExactBs(t: Double): Double {
        val T = totalLenS
        if (T <= 0.0) return 0.0
        if (t <= 0.0) return 0.0
        if (t >= T) return 1.0

        if (times.isEmpty() || totalCount <= 0L) {
            // no-sample semantics: always watch full => no leave before T
            return 0.0
        }

        // upper_bound(times, t) - 1
        var lo = 0
        var hi = times.size
        while (lo < hi) {
            val mid = lo + (hi - lo) / 2
            if (times[mid] <= t) lo = mid + 1 else hi = mid
        }
        val idx = lo - 1
        if (idx < 0) return 0.0

        val cntLe = prefix[idx]
        return (cntLe.toDouble() / totalCount.toDouble()).coerceIn(0.0, 1.0)
    }

    // ============================================================
    // Grid cache: build + O(1) interpolations
    // ============================================================

    /**
     * Build grid cache so that:
     *   gridCdf[i] matches exact CDF at grid points (sweep cum count),
     *   gridIntSurv is trapezoid integral of survival on grid.
     */
    private fun buildGridCache() {
        freeGrid()

        val T = totalLenS
        if (T <= 0.0) return

        var step = dt
        if (step <= 1e-9) step = 0.05

        var nbin = ceil(T / step).toInt()
        if (nbin < 1) nbin = 1
        val gn = nbin + 1

        val gcdf = DoubleArray(gn)
        val gint = DoubleArray(gn)

        // no-sample semantics: F(t<T)=0, F(T)=1
        if (times.isEmpty() || totalCount <= 0L) {
            for (i in 0 until gn) {
                val ti = i * step
                gcdf[i] = if (ti >= T) 1.0 else 0.0
            }
            gint[0] = 0.0
            for (i in 1 until gn) {
                var t0 = (i - 1) * step
                var t1 = i * step
                if (t0 > T) t0 = T
                if (t1 > T) t1 = T
                val h = t1 - t0
                val S0 = 1.0 - gcdf[i - 1]
                val S1 = 1.0 - gcdf[i]
                gint[i] = gint[i - 1] + 0.5 * (S0 + S1) * h
            }

            gridDt = step
            gridN = gn
            gridCdf = gcdf
            gridIntSurv = gint
            return
        }

        // sweep pointer over exact samples to ensure grid points are exact
        var cum = 0L
        var p = 0

        gcdf[0] = 0.0
        for (i in 1 until gn) {
            var ti = i * step
            if (ti > T) ti = T

            while (p < times.size && times[p] <= ti) {
                // counts for times[p] = prefix delta
                val prev = if (p == 0) 0L else prefix[p - 1]
                val cur = prefix[p]
                val cnt = cur - prev
                cum += cnt
                p++
            }

            gcdf[i] = clip01(cum.toDouble() / totalCount.toDouble())
        }
        gcdf[gn - 1] = 1.0 // enforce

        // integral of survival on grid (trapezoid)
        gint[0] = 0.0
        for (i in 1 until gn) {
            var t0 = (i - 1) * step
            var t1 = i * step
            if (t0 > T) t0 = T
            if (t1 > T) t1 = T
            val h = t1 - t0
            val S0 = 1.0 - gcdf[i - 1]
            val S1 = 1.0 - gcdf[i]
            gint[i] = gint[i - 1] + 0.5 * (S0 + S1) * h
        }

        gridDt = step
        gridN = gn
        gridCdf = gcdf
        gridIntSurv = gint
    }

    /** O(1) grid CDF interpolation (same as your C grid_cdf_interp) */
    private fun gridCdfInterp(t: Double): Double {
        val T = totalLenS
        val gcdf = gridCdf ?: return 0.0
        if (T <= 0.0 || gridN < 2 || gridDt <= 0.0) return 0.0

        if (t <= 0.0) return 0.0
        if (t >= T) return 1.0

        val dt = gridDt
        val nbin = gridN - 1

        var idx = floor(t / dt).toInt()
        if (idx < 0) idx = 0
        if (idx >= nbin) idx = nbin - 1

        val t0 = idx * dt
        var t1 = (idx + 1) * dt
        if (t1 > T) t1 = T

        val h = t1 - t0
        if (h <= EPS) return gcdf[idx]

        val f0 = gcdf[idx]
        val f1 = gcdf[idx + 1]
        val a = (t - t0) / h
        return clip01(f0 + a * (f1 - f0))
    }

    /** O(1) integral-of-survival interpolation (same as your C grid_int_surv_interp) */
    private fun gridIntSurvInterp(t: Double): Double {
        val T = totalLenS
        val gcdf = gridCdf ?: return 0.0
        val gint = gridIntSurv ?: return 0.0
        if (T <= 0.0 || gridN < 2 || gridDt <= 0.0) return 0.0

        if (t <= 0.0) return 0.0
        if (t >= T) return gint[gridN - 1]

        val dt = gridDt
        val nbin = gridN - 1

        var idx = floor(t / dt).toInt()
        if (idx < 0) idx = 0
        if (idx >= nbin) idx = nbin - 1

        val t0 = idx * dt
        var t1 = (idx + 1) * dt
        if (t1 > T) t1 = T

        val h = t1 - t0
        if (h <= EPS) return gint[idx]

        val I0 = gint[idx]
        val F0 = gcdf[idx]
        val F1 = gcdf[idx + 1]
        val S0 = 1.0 - F0
        val S1 = 1.0 - F1

        val a = (t - t0) / h
        val St = S0 + a * (S1 - S0)

        val d = t - t0
        val add = 0.5 * (S0 + St) * d
        return I0 + add
    }

    /**
     * Print a brief distribution summary to logcat.
     *
     * - quantiles: t at given CDF levels (approx; uses grid if present, otherwise uses exact BS search)
     * - samples: a few (t, F(t), S(t)) points for eyeballing
     */
    fun logBriefDistribution(
        quantiles: DoubleArray = doubleArrayOf(0.10, 0.25, 0.50, 0.75, 0.90, 0.95, 0.99),
        samplePoints: Int = 10,
        tag: String = TAG,
    ) {
        val T = totalLenS
        if (T <= 0.0) {
            Log.i(tag, "SwitchModel: empty (T<=0). loaded=$loadedFile")
            return
        }

        val n = times.size
        val tc = totalCount
        Log.i(tag, "SwitchModel: loaded=$loadedFile, T=${"%.3f".format(T)}s, nSwitch=$n, totalCount=$tc, dt=${"%.3f".format(gridDt.takeIf { it > 0 } ?: dt)}")

        // ---- quantiles ----
        val sbq = StringBuilder()
        sbq.append("  Quantiles (t @ F=tau): ")
        for (q in quantiles) {
            val qq = q.coerceIn(0.0, 1.0)
            val tq = invCdfApprox(qq)
            sbq.append("p${(qq * 100).toInt()}=${"%.3f".format(tq)}s  ")
        }
        Log.i(tag, sbq.toString())

        // ---- samples ----
        val m = max(2, samplePoints)
        val sbs = StringBuilder()
        sbs.append("  Samples (t, F(t), S(t)):\n")
        for (i in 0 until m) {
            val tt = (T * i.toDouble() / (m - 1).toDouble()).coerceIn(0.0, T)
            val F = cdf(tt)
            val S = 1.0 - F
            sbs.append("    t=${"%.3f".format(tt)}  F=${"%.4f".format(F)}  S=${"%.4f".format(S)}\n")
        }
        Log.i(tag, sbs.toString())
    }

    /**
     * Approximate inverse CDF:
     *   return smallest t such that F(t) >= q
     *
     * Prefer grid (O(gridN)), fallback to exact sample array (O(log n)).
     * This is only for logging / diagnostics.
     */
    private fun invCdfApprox(q: Double): Double {
        val qq = q.coerceIn(0.0, 1.0)
        val T = totalLenS
        if (T <= 0.0) return 0.0
        if (qq <= 0.0) return 0.0
        if (qq >= 1.0) return T

        val gc = gridCdf
        if (gc != null && gridN >= 2 && gridDt > 0.0) {
            // linear scan on grid (gridN usually not huge; OK for logging)
            var i = 1
            while (i < gridN && gc[i] < qq) i++
            if (i <= 0) return 0.0
            if (i >= gridN) return T

            val f0 = gc[i - 1]
            val f1 = gc[i]
            val t0 = (i - 1) * gridDt
            var t1 = i * gridDt
            if (t1 > T) t1 = T

            val df = f1 - f0
            if (kotlin.math.abs(df) <= EPS) return t1.coerceIn(0.0, T)

            val a = ((qq - f0) / df).coerceIn(0.0, 1.0)
            return (t0 + a * (t1 - t0)).coerceIn(0.0, T)
        }

        // fallback: exact points (times/prefix)
        if (times.isEmpty() || totalCount <= 0L) return T // no-sample => watch full

        val target = qq * totalCount.toDouble()
        // find first prefix >= target
        var lo = 0
        var hi = prefix.size
        while (lo < hi) {
            val mid = lo + (hi - lo) / 2
            if (prefix[mid].toDouble() >= target) hi = mid else lo = mid + 1
        }
        val idx = lo.coerceIn(0, times.size - 1)
        return times[idx].coerceIn(0.0, T)
    }

    /**
     * Optional: verify grid interpolation error against exact BS CDF at some points.
     * Useful if you worry about dt too large.
     */
    fun verifyGridError(points: Int = 200, tag: String = TAG) {
        val T = totalLenS
        val gc = gridCdf
        if (T <= 0.0 || gc == null || gridN < 2 || gridDt <= 0.0) {
            Log.i(tag, "verifyGridError: no grid cache, skip.")
            return
        }
        var maxErr = 0.0
        var atT = 0.0
        for (i in 0 until points) {
            val tt = (T * (i + 0.5) / points.toDouble()).coerceIn(0.0, T)
            val g = gridCdfInterp(tt)
            val e = cdfExactBs(tt)
            val err = kotlin.math.abs(g - e)
            if (err > maxErr) {
                maxErr = err
                atT = tt
            }
        }
        Log.i(tag, "verifyGridError: max|grid-exact|=${"%.6f".format(maxErr)} at t=${"%.3f".format(atT)}s (dt=${"%.3f".format(gridDt)})")
    }
}