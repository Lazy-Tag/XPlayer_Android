package com.example.xquicdemo.xplayer.ui

interface XPlayerUiCallback {

    data class PlaybackSnapshot(
        val currIndex: Int,
        val playedTimeSec: Double,
        val bufferedTimeSec: Double,
        val rebufferingTimeSec: Double,
        val startTimeSec: Double,
        val consumedIndex: Int,
        val transIndex: Int,
        val chunkCount: Int
    )

    data class DownloadSnapshot(
        val inflight: Int,
        val queueSize: Int,
        val queueCap: Int,
        val downloadingVideo: Int,
        val downloadingChunk: Int,
        val downloadingRep: Int,
        val recvBytes: Long,
        val consumeBytes: Long,
        val qoeWin: Double,
        val wasteRateWin: Double
    )

    /**
     * playWindow 内所有视频的缓存视图快照：
     * - 行 = videoIndex (0..playWindow-1)
     * - 列 = chunkIndex (0..chunkCount-1)
     * - state：见 CacheState
     * - repIndex：用于给 chunk 上色（不同清晰度不同色）
     */
    data class CacheSnapshot(
        val playWindow: Int,
        val chunkCount: Int,
        val currIndex: Int,
        val states: IntArray,   // length = playWindow * chunkCount
        val repIndex: IntArray  // length = playWindow * chunkCount
    )

    object CacheState {
        const val EMPTY = 0     // 未请求/未知
        const val QUEUED = 1    // 在 requestQueue 里
        const val INFLIGHT = 2  // 正在下载
        const val DONE = 3      // 下载完成（未播放）
        const val CONSUMED = 4  // 已播放
        const val FAILED = 5    // 失败
    }

    fun onMetaReady(videoSize: Int, chunkCount: Int, chunkDurationSec: Double) {}

    fun onPlaybackUpdate(snap: PlaybackSnapshot) {}

    fun onDownloadUpdate(snap: DownloadSnapshot) {}

    /** ✅ 新增：缓存视图更新 */
    fun onCacheViewUpdate(snap: CacheSnapshot) {}
}
