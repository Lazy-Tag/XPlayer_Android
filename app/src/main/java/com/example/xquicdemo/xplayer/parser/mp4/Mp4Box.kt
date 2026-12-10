package com.example.xquicdemo.xplayer.parser.mp4

import com.example.xquicdemo.xplayer.parser.mp4.Mp4Common.be32
import com.example.xquicdemo.xplayer.parser.mp4.Mp4Common.be64

data class Mp4Box(
    val type: String,
    val size: Long,
    val payload: ByteArray,
    val payloadOff: Int,
    val payloadSize: Int
) {
    var children: MutableList<Mp4Box> = mutableListOf()
}

object Mp4BoxParser {

    private val CONTAINERS = setOf(
        "moov","trak","mdia","minf","stbl","dinf","mvex","moof","traf","mfra","meta","udta"
    )

    private fun isContainer(tp: String): Boolean = CONTAINERS.contains(tp)

    private fun readHdr(buf: ByteArray, off: Int, len: Int): Pair<Long, Int>? {
        if (len < 8) return null
        val s32 = be32(buf, off).toLong()
        if (s32 == 0L) return null
        return if (s32 == 1L) {
            if (len < 16) return null
            val size = be64(buf, off + 8)
            val hdr = 16
            if (size < hdr || size > len.toLong()) null else Pair(size, hdr)
        } else {
            val size = s32
            val hdr = 8
            if (size < hdr || size > len.toLong()) null else Pair(size, hdr)
        }
    }

    private fun parseChildren(parent: Mp4Box) {
        if (!isContainer(parent.type)) return
        var o = 0
        val pOff = parent.payloadOff
        val pSz = parent.payloadSize
        val b = parent.payload

        // first pass count
        var cnt = 0
        while (o + 8 <= pSz) {
            val hdr = readHdr(b, pOff + o, pSz - o) ?: break
            val size = hdr.first.toInt()
            cnt++
            o += size
        }
        if (cnt == 0) return

        // second pass build
        o = 0
        repeat(cnt) {
            val hdr = readHdr(b, pOff + o, pSz - o) ?: return@repeat
            val size = hdr.first
            val hsz = hdr.second
            val tp = String(b, pOff + o + 4, 4, Charsets.ISO_8859_1)
            val child = Mp4Box(
                type = tp,
                size = size,
                payload = b,
                payloadOff = pOff + o + hsz,
                payloadSize = (size - hsz).toInt()
            )
            parent.children.add(child)
            parseChildren(child)
            o += size.toInt()
        }
    }

    /**
     * 对齐 C: xqc_box_parse_init
     * 输入 buf 为 init+index 的连续 bytes（range=init_s-index_e 的响应体）
     * 返回 roots = [ftyp, moov]（moov 会递归 children）
     */
    fun parseInit(buf: ByteArray, len: Int = buf.size): Pair<List<Mp4Box>, Int /*moovPayloadOff*/>? {
        if (len < 16) return null

        // 1) ftyp 必须在开头
        val h0 = readHdr(buf, 0, len) ?: return null
        val s0 = h0.first.toInt()
        if (String(buf, 4, 4, Charsets.ISO_8859_1) != "ftyp") return null
        val ftypHdr = h0.second
        val ftyp = Mp4Box("ftyp", h0.first, buf, ftypHdr, s0 - ftypHdr)

        // 2) 找 moov（中间允许 free）
        var o = s0
        var moovOff = -1
        var moovSize = 0
        var moovHdr = 0
        while (o + 8 <= len) {
            val h = readHdr(buf, o, len - o) ?: return null
            val size = h.first.toInt()
            val tp = String(buf, o + 4, 4, Charsets.ISO_8859_1)
            if (tp == "moov") {
                moovOff = o
                moovSize = size
                moovHdr = h.second
                break
            }
            o += size
        }
        if (moovOff < 0) return null

        val moov = Mp4Box(
            "moov",
            moovSize.toLong(),
            buf,
            moovOff + moovHdr,
            moovSize - moovHdr
        )
        parseChildren(moov)

        return Pair(listOf(ftyp, moov), moov.payloadOff)
    }

    fun child(parent: Mp4Box?, type: String): Mp4Box? {
        if (parent == null) return null
        return parent.children.firstOrNull { it.type == type }
    }

    fun path(start: Mp4Box?, path: Array<String>): Mp4Box? {
        var cur = start
        for (p in path) {
            cur = child(cur, p) ?: return null
        }
        return cur
    }
}
