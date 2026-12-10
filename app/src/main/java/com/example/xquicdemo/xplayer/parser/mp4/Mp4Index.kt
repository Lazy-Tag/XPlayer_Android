object Mp4Index {

    private fun be32(buf: ByteArray, off: Int): Long {
        return ((buf[off].toLong() and 0xFF) shl 24) or
                ((buf[off + 1].toLong() and 0xFF) shl 16) or
                ((buf[off + 2].toLong() and 0xFF) shl 8) or
                (buf[off + 3].toLong() and 0xFF)
    }

    private fun be64(buf: ByteArray, off: Int): Long {
        return (be32(buf, off) shl 32) or be32(buf, off + 4)
    }

    data class SidxInfo(
        val boxSize: Long,
        val firstOffset: Long,
        val refSizes: LongArray
    )

    /** buf[off .. off+avail) 内找到 sidx 起点，返回 (sidxOff, boxSize) */
    fun findSidx(buf: ByteArray, start: Int, endExclusive: Int): Pair<Int, Int>? {
        var p = start
        while (p + 8 <= endExclusive) {
            val sz = be32(buf, p).toInt()
            if (sz <= 0 || p + sz > endExclusive) return null
            val tp = String(buf, p + 4, 4, Charsets.US_ASCII)
            if (tp == "sidx") return p to sz
            p += sz
        }
        return null
    }

    /** 解析 sidx（要求 off 指向 box header 开始） */
    fun parseSidx(buf: ByteArray, off: Int, avail: Int): SidxInfo? {
        if (avail < 12) return null

        val boxSize = be32(buf, off)
        if (boxSize <= 0 || boxSize > avail.toLong()) return null
        val tp = String(buf, off + 4, 4, Charsets.US_ASCII)
        if (tp != "sidx") return null

        var p = off + 8
        val version = buf[p].toInt() and 0xFF
        p += 4 // version+flags

        p += 4 + 4 // reference_ID + timescale

        if (version == 0) p += 4 else p += 8 // earliest_presentation_time

        val firstOffset =
            if (version == 0) {
                val v = be32(buf, p); p += 4; v
            } else {
                val v = be64(buf, p); p += 8; v
            }

        p += 2 // reserved

        val refCount = ((buf[p].toInt() and 0xFF) shl 8) or (buf[p + 1].toInt() and 0xFF)
        p += 2

        val sizes = LongArray(refCount)
        for (i in 0 until refCount) {
            if (p + 12 > off + boxSize) return null
            val entry1 = be32(buf, p) // unsigned 32
            p += 4
            sizes[i] = entry1 and 0x7FFFFFFFL // ✅ mask reference_type bit
            p += 4 + 4 // skip duration + SAP
        }

        return SidxInfo(boxSize = boxSize, firstOffset = firstOffset, refSizes = sizes)
    }

    /**
     * ✅ 正确构造 ranges
     *
     * absFileBase: 你的 bytes[0] 对应文件的绝对 offset（你那次请求是 bytes=initS-idxE，所以 absFileBase=initS）
     * sidxOff: sidx box 在 bytes[] 内的偏移
     */
    fun buildRanges(absFileBase: Long, buf: ByteArray, sidxOff: Int, sidxAvail: Int): List<String>? {
        val info = parseSidx(buf, sidxOff, sidxAvail) ?: return null

        val absSidxStart = absFileBase + sidxOff.toLong()
        val absSidxEndExclusive = absSidxStart + info.boxSize  // ✅ sidx box 结束处（exclusive）
        var offset = absSidxEndExclusive + info.firstOffset     // ✅ first_offset 基准正确

        val out = ArrayList<String>(info.refSizes.size)
        for (sz in info.refSizes) {
            if (sz <= 0) return null
            val b = offset
            val e = offset + sz - 1
            out.add("bytes=$b-$e")
            offset += sz
        }
        return out
    }
}