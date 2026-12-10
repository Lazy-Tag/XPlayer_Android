package com.example.xquicdemo.xplayer.video

/**
 * 一个可增长的字节缓冲。支持：
 * - reset(): 清长度但保留容量（不一定释放大内存）
 * - release(): 释放容量，把内部数组替换成很小的数组（真正 free 大块内存）
 */
class VideoBuffer(initialCap: Int = 0) {

    private var buf: ByteArray = if (initialCap > 0) ByteArray(initialCap) else ByteArray(0)
    private var len: Int = 0

    fun size(): Int = len

    fun isEmpty(): Boolean = len <= 0

    fun write(src: ByteArray, off: Int, size: Int) {
        if (size <= 0) return
        val o = off.coerceAtLeast(0)
        val n = size.coerceAtMost(src.size - o).coerceAtLeast(0)
        if (n <= 0) return
        ensureCapacity(len + n)
        System.arraycopy(src, o, buf, len, n)
        len += n
    }

    fun toByteArray(): ByteArray {
        if (len <= 0) return ByteArray(0)
        return buf.copyOfRange(0, len)
    }

    fun reset() {
        len = 0
    }

    /**
     * ✅ 真正释放内存：丢掉大数组
     * 注意：如果你还握着旧 buf 的引用（不应该），那不会释放。
     */
    fun release() {
        buf = ByteArray(0)
        len = 0
    }

    private fun ensureCapacity(need: Int) {
        if (need <= buf.size) return
        // 扩容策略：至少翻倍
        var newCap = maxOf(8, buf.size)
        while (newCap < need) newCap = newCap * 2
        val nb = ByteArray(newCap)
        if (len > 0) System.arraycopy(buf, 0, nb, 0, len)
        buf = nb
    }
}
