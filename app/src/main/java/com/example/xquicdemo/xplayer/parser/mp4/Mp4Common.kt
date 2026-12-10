package com.example.xquicdemo.xplayer.parser.mp4

object Mp4Common {
    fun be32(b: ByteArray, off: Int): Long {
        return ((b[off].toInt() and 0xff) shl 24 or
                (b[off + 1].toInt() and 0xff) shl 16 or
                (b[off + 2].toInt() and 0xff) shl 8 or
                (b[off + 3].toInt() and 0xff)).toLong() and 0xffffffffL
    }

    fun be64(b: ByteArray, off: Int): Long {
        val hi = be32(b, off)
        val lo = be32(b, off + 4)
        return (hi shl 32) or lo
    }

    fun u32(x: Long): Long = x and 0xffffffffL
}
