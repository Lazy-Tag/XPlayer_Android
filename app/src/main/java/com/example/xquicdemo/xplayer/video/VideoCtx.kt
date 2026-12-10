package com.example.xquicdemo.xplayer.video

class VideoCtx {
    var wallTs: Double = 0.0
    var chunks: Array<Chunk?>? = null

    var bufferedTime: Double = 0.0
    var playedTime: Double = 0.0

    var consumedIndex: Int = -1
    var transIndex: Int = 0
    var streamId: Long = 0

    var repInitSize: Int = 0
    var repCount: Int = 0
    var chunkCount: Int = 0

    var bitrates: IntArray? = null
    var switchModel: SwitchModel? = null

    @Volatile
    var state: VideoState = VideoState.PAUSING

    var lastRepIndex: Int = -1
    var recvSize: Long = 0
}