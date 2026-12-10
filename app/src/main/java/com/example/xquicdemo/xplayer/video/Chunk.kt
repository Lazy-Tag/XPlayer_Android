package com.example.xquicdemo.xplayer.video

import com.example.xquicdemo.xplayer.parser.MpdRepresentation

/**
 * 一个 chunk 的下载/消费状态
 *
 * ✅ 下载完成后：解析出 frames，并把原始 data 释放掉，后续只用 frames 做消费/统计。
 */
class Chunk {
    var rep: MpdRepresentation? = null

    var requestSize: Long = 0L
    var recvSize: Long = 0L

    var done: Boolean = false
    var failed: Boolean = false

    var consumedBytes: Long = 0L

    // 下载期间写入；下载完成后会 release
    val data: VideoBuffer = VideoBuffer()

    // 解析出的帧信息（消费/统计只依赖它）
    var frames: List<FrameInfo>? = null
    var nextFrameIdx: Int = 0
    var chunkDurSec: Double = 0.0

    /**
     * 每个 frame 是否“已下载就绪”。
     * 这里按你的需求：chunk 完成时就把所有 frame 标记为 ready。
     */
    var frameReady: BooleanArray? = null

    fun markAllFramesReady() {
        val n = frames?.size ?: 0
        frameReady = if (n > 0) BooleanArray(n) { true } else null
    }

    /**
     * ✅ 释放真实收到的数据（大内存）
     */
    fun freeDownloadedBytes() {
        data.release()
    }

    fun resetForReuse() {
        rep = null
        requestSize = 0L
        recvSize = 0L
        done = false
        failed = false
        consumedBytes = 0L
        frames = null
        nextFrameIdx = 0
        chunkDurSec = 0.0
        frameReady = null
        data.release()
    }
}
