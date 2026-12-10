package com.example.xquicdemo.xplayer

import android.content.Context
import android.graphics.Canvas
import android.graphics.Color
import android.graphics.Paint
import android.util.AttributeSet
import android.view.View
import com.example.xquicdemo.xplayer.ui.XPlayerTelemetryCache
import com.example.xquicdemo.xplayer.ui.XPlayerUiCallback
import kotlin.math.max
import kotlin.math.min

class CacheGridView @JvmOverloads constructor(
    context: Context,
    attrs: AttributeSet? = null
) : View(context, attrs) {

    // 当前展示数据
    private var playWindow: Int = 0
    private var chunkCount: Int = 0
    private var currIndex: Int = 0
    private var states: IntArray = IntArray(0)
    private var reps: IntArray = IntArray(0)

    // 可调参数
    private val cellGapPx = dp(1f)
    private val outerPadPx = dp(4f)
    private val rowGapPx = dp(2f)
    private val labelWidthPx = dp(58f)

    private val paintFill = Paint(Paint.ANTI_ALIAS_FLAG).apply { style = Paint.Style.FILL }
    private val paintStroke = Paint(Paint.ANTI_ALIAS_FLAG).apply {
        style = Paint.Style.STROKE
        strokeWidth = dp(1f)
        color = Color.WHITE
    }
    private val paintThin = Paint(Paint.ANTI_ALIAS_FLAG).apply {
        style = Paint.Style.STROKE
        strokeWidth = dp(0.5f)
        color = Color.argb(80, 0, 0, 0)
    }
    private val paintCurrRow = Paint(Paint.ANTI_ALIAS_FLAG).apply {
        style = Paint.Style.STROKE
        strokeWidth = dp(2f)
        color = Color.WHITE
    }
    private val paintLabel = Paint(Paint.ANTI_ALIAS_FLAG).apply {
        color = Color.WHITE
        textSize = dp(10f)
    }

    fun updateSnapshot(snap: XPlayerUiCallback.CacheSnapshot) {
        this.playWindow = max(0, snap.playWindow)
        this.chunkCount = max(0, snap.chunkCount)
        this.currIndex = snap.currIndex
        this.states = snap.states.copyOf()
        this.reps = snap.repIndex.copyOf()
        updateAccessibilitySummary()
        invalidate()
    }

    fun updateSnapshot(snap: XPlayerTelemetryCache) {
        this.playWindow = max(0, snap.videoCount)
        this.chunkCount = max(0, snap.chunkCount)
        this.currIndex = snap.currentVideoIndex
        this.states = snap.states.copyOf()
        this.reps = snap.representationIndices.copyOf()
        updateAccessibilitySummary()
        invalidate()
    }

    fun clearSnapshot() {
        playWindow = 0
        chunkCount = 0
        currIndex = 0
        states = IntArray(0)
        reps = IntArray(0)
        contentDescription = "Cache grid unavailable"
        invalidate()
    }

    override fun onDraw(canvas: Canvas) {
        super.onDraw(canvas)

        if (playWindow <= 0 || chunkCount <= 0) {
            // 空白背景
            canvas.drawColor(Color.argb(20, 0, 0, 0))
            return
        }

        if (currIndex !in 0 until playWindow) return
        val visibleRange = currIndex until min(playWindow, currIndex + 3)
        val visibleRows = visibleRange.count()
        val w = width.toFloat()
        val h = height.toFloat()

        // 每行高度
        val usableH = max(1f, h - 2 * outerPadPx)
        val gridLeft = outerPadPx + labelWidthPx
        val usableW = max(1f, w - gridLeft - outerPadPx)

        val totalRowGap = rowGapPx * (visibleRows - 1)
        val rowH = max(1f, (usableH - totalRowGap) / visibleRows)

        // 每个 chunk 宽度
        val totalCellGap = cellGapPx * (chunkCount - 1)
        val cellW = max(1f, (usableW - totalCellGap) / chunkCount)

        // 背景
        canvas.drawColor(Color.argb(15, 0, 0, 0))

        visibleRange.forEachIndexed { row, v ->
            val top = outerPadPx + row * (rowH + rowGapPx)
            val bottom = top + rowH
            val label = if (row == 0) "当前 V${v + 1}" else "后$row V${v + 1}"
            val baseline = top + (rowH - (paintLabel.descent() + paintLabel.ascent())) / 2f
            canvas.drawText(label, outerPadPx, baseline, paintLabel)

            for (c in 0 until chunkCount) {
                val left = gridLeft + c * (cellW + cellGapPx)
                val right = left + cellW

                val idx = v * chunkCount + c
                val st = states.getOrNull(idx) ?: XPlayerUiCallback.CacheState.EMPTY
                val rep = reps.getOrNull(idx) ?: 0

                // 基础颜色：按 repIndex 上色（不同清晰度不同色）
                val baseColor = colorForRep(rep)

                // 根据状态调色/覆盖
                val fillColor = when (st) {
                    XPlayerUiCallback.CacheState.CONSUMED -> darken(baseColor, 0.55f)   // 已播放更深
                    XPlayerUiCallback.CacheState.DONE -> baseColor                       // 已下载
                    XPlayerUiCallback.CacheState.INFLIGHT -> brighten(baseColor, 0.25f) // inflight 更亮
                    XPlayerUiCallback.CacheState.QUEUED -> Color.argb(180, 180, 180, 180) // 排队灰
                    XPlayerUiCallback.CacheState.FAILED -> Color.argb(220, 220, 40, 40) // 失败红
                    else -> Color.argb(70, 120, 120, 120)                               // 空/未请求
                }

                paintFill.color = fillColor
                canvas.drawRect(left, top, right, bottom, paintFill)

                // 细网格线
                canvas.drawRect(left, top, right, bottom, paintThin)

                // inflight：加粗边框
                if (st == XPlayerUiCallback.CacheState.INFLIGHT) {
                    canvas.drawRect(left, top, right, bottom, paintStroke)
                }
            }

            // 当前播放视频行：加一个外框提示
            if (v == currIndex) {
                val l = gridLeft
                val r = gridLeft + chunkCount * cellW + (chunkCount - 1) * cellGapPx
                canvas.drawRect(l, top, r, bottom, paintCurrRow)
            }
        }
    }

    // --- 颜色策略：repIndex -> HSV 色相 ---
    private fun colorForRep(rep: Int): Int {
        if (rep < 0) return Color.rgb(90, 115, 135)
        // rep 越大色相偏移，保证区分度
        val hue = (rep * 47f) % 360f
        val sat = 0.65f
        val valV = 0.90f
        return Color.HSVToColor(floatArrayOf(hue, sat, valV))
    }

    private fun darken(color: Int, factor: Float): Int {
        val f = factor.coerceIn(0f, 1f)
        val a = Color.alpha(color)
        val r = (Color.red(color) * f).toInt()
        val g = (Color.green(color) * f).toInt()
        val b = (Color.blue(color) * f).toInt()
        return Color.argb(a, r, g, b)
    }

    private fun brighten(color: Int, add: Float): Int {
        val a = Color.alpha(color)
        val r = min(255, (Color.red(color) * (1f + add)).toInt())
        val g = min(255, (Color.green(color) * (1f + add)).toInt())
        val b = min(255, (Color.blue(color) * (1f + add)).toInt())
        return Color.argb(a, r, g, b)
    }

    private fun dp(x: Float): Float {
        return x * resources.displayMetrics.density
    }

    private fun updateAccessibilitySummary() {
        var loading = 0
        var downloaded = 0
        var consumed = 0
        if (currIndex in 0 until playWindow) {
            val visibleEnd = min(playWindow, currIndex + 3)
            for (videoIndex in currIndex until visibleEnd) {
                repeat(chunkCount) { chunkIndex ->
                    when (states.getOrNull(videoIndex * chunkCount + chunkIndex)) {
                        XPlayerUiCallback.CacheState.INFLIGHT -> loading++
                        XPlayerUiCallback.CacheState.DONE -> downloaded++
                        XPlayerUiCallback.CacheState.CONSUMED -> consumed++
                    }
                }
            }
        }
        val visibleEnd = min(playWindow, currIndex + 3)
        contentDescription =
            "Cache grid, videos ${currIndex + 1} through $visibleEnd, " +
                "$chunkCount chunks each, current video ${currIndex + 1}, loading $loading, " +
                "downloaded $downloaded, consumed $consumed"
    }
}
