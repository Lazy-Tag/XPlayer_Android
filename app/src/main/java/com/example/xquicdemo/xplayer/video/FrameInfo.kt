package com.example.xquicdemo.xplayer.video

data class FrameInfo(
    val startSec: Double,
    val durSec: Double,
    val bytes: Int,
    val kbps: Double
)