package com.example.xquicdemo.xplayer

import com.example.xquicdemo.xplayer.video.SwitchModel
import com.example.xquicdemo.xplayer.video.VideoCtx
import com.example.xquicdemo.xplayer.video.VideoState

data class XPlayerRuntimeView(
    val videoSize: Int,
    val currIndex: Int,
    val chunkDurationS: Double,
    val videos: Array<VideoView?>
) {
    data class VideoView(
        val transIndex: Int,
        val chunkCount: Int,
        val wallTs: Double,
        val state: VideoState,
        val switchModel: SwitchModel?
    )

    companion object {
        fun from(src: Array<VideoCtx?>, curr: Int, chunkDur: Double): XPlayerRuntimeView {
            val vv = Array<VideoView?>(src.size) { i ->
                val v = src[i] ?: return@Array null
                VideoView(
                    transIndex = v.transIndex,
                    chunkCount = v.chunkCount,
                    wallTs = v.wallTs,
                    state = v.state,
                    switchModel = v.switchModel
                )
            }
            return XPlayerRuntimeView(
                videoSize = src.size,
                currIndex = curr.coerceIn(0, src.size - 1),
                chunkDurationS = chunkDur,
                videos = vv
            )
        }
    }
}