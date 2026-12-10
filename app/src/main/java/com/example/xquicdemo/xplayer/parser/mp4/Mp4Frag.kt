package com.example.xquicdemo.xplayer.parser.mp4

import com.example.xquicdemo.xplayer.video.FrameInfo
import kotlin.math.max

object Mp4FragParser {

    data class Trex(
        val defDur: Int,
        val defSize: Int,
        val defFlags: Int
    )

    data class ChunkFrames(
        val frames: List<FrameInfo>,
        val durSec: Double,
        val moofSize: Int
    )

    /**
     * 解析 chunk 前段（包含 moof）得到每帧 bytes/dur/start。
     *
     * @param moovBytes: 必须包含 moov（最好是 init+index 那段完整 bytes）
     * @param chunkBytes: 本次 segment bytes（开头应包含 moof；或至少在前面能找到 moof）
     */
    fun parseFramesFromChunk(moovBytes: ByteArray, chunkBytes: ByteArray): ChunkFrames? {
        val timescale = parseTimescaleFromMoov(moovBytes) ?: return null
        val trex = parseTrexFromMoov(moovBytes) ?: return null

        // 1) 找 moof
        val moof = findBox(chunkBytes, 0, chunkBytes.size, "moof") ?: return null
        val moofOff = moof.first
        val moofSize = moof.second

        val moofHdr = boxHeaderSize(chunkBytes, moofOff) ?: return null
        val moofPayloadOff = moofOff + moofHdr
        val moofPayloadEnd = moofOff + moofSize
        if (moofPayloadOff > moofPayloadEnd || moofPayloadEnd > chunkBytes.size) return null

        // 2) 在 moof payload 里找 traf
        val traf = findBox(chunkBytes, moofPayloadOff, moofPayloadEnd, "traf") ?: return null
        val trafOff = traf.first
        val trafSize = traf.second

        val trafHdr = boxHeaderSize(chunkBytes, trafOff) ?: return null
        val trafPayloadOff = trafOff + trafHdr
        val trafPayloadEnd = trafOff + trafSize
        if (trafPayloadOff > trafPayloadEnd || trafPayloadEnd > chunkBytes.size) return null

        // 3) ✅ 在 traf 的 payload 里找 trun（这是你原来最大 bug）
        val trun = findBox(chunkBytes, trafPayloadOff, trafPayloadEnd, "trun") ?: return null
        val trunOff = trun.first
        val trunSize = trun.second

        val trunHdr = boxHeaderSize(chunkBytes, trunOff) ?: return null
        val trunPayloadOff = trunOff + trunHdr
        val trunEnd = trunOff + trunSize
        if (trunPayloadOff + 8 > trunEnd || trunEnd > chunkBytes.size) return null

        // 4) trun fullbox: version(1) + flags(3) + sample_count(4) + ...
        val ver = u8(chunkBytes, trunPayloadOff)
        val flags = (u8(chunkBytes, trunPayloadOff + 1) shl 16) or
                (u8(chunkBytes, trunPayloadOff + 2) shl 8) or
                (u8(chunkBytes, trunPayloadOff + 3))

        val sampleCount = be32(chunkBytes, trunPayloadOff + 4)
        var idx = trunPayloadOff + 8

        // data_offset
        if ((flags and 0x000001) != 0) idx += 4
        // first_sample_flags
        if ((flags and 0x000004) != 0) idx += 4

        val hasDur = (flags and 0x000100) != 0
        val hasSize = (flags and 0x000200) != 0
        val hasFlags = (flags and 0x000400) != 0
        val hasCto = (flags and 0x000800) != 0

        if (sampleCount < 0) return null

        val frames = ArrayList<FrameInfo>(max(0, sampleCount))
        var t = 0L
        var totalDur = 0.0

        for (i in 0 until sampleCount) {
            // 每一项都要先检查边界
            val dur = if (hasDur) {
                if (idx + 4 > trunEnd) return null
                val v = be32(chunkBytes, idx); idx += 4; v
            } else trex.defDur

            val size = if (hasSize) {
                if (idx + 4 > trunEnd) return null
                val v = be32(chunkBytes, idx); idx += 4; v
            } else trex.defSize

            if (hasFlags) {
                if (idx + 4 > trunEnd) return null
                idx += 4
            }
            if (hasCto) {
                if (idx + 4 > trunEnd) return null
                idx += 4
            }

            val startSec = t.toDouble() / timescale.toDouble()
            val durSec = dur.toDouble() / timescale.toDouble()
            val kbps = if (durSec > 1e-12) (size * 8.0 / durSec) / 1000.0 else 0.0

            frames.add(FrameInfo(startSec, durSec, size, kbps))

            totalDur += durSec
            t += dur.toLong()
        }

        return ChunkFrames(frames = frames, durSec = totalDur, moofSize = moofSize)
    }

    // ----------------- moov parsing (mdhd/trex) -----------------

    /**
     * 解析 moov -> trak -> mdia -> mdhd 的 timescale
     */
    private fun parseTimescaleFromMoov(moovBytes: ByteArray): Int? {
        val moov = findBox(moovBytes, 0, moovBytes.size, "moov") ?: return null
        val moovOff = moov.first
        val moovSize = moov.second

        val moovHdr = boxHeaderSize(moovBytes, moovOff) ?: return null
        val moovPayloadOff = moovOff + moovHdr
        val moovPayloadEnd = moovOff + moovSize
        if (moovPayloadOff > moovPayloadEnd || moovPayloadEnd > moovBytes.size) return null

        val trak = findBox(moovBytes, moovPayloadOff, moovPayloadEnd, "trak") ?: return null
        val trakOff = trak.first
        val trakSize = trak.second

        val trakHdr = boxHeaderSize(moovBytes, trakOff) ?: return null
        val trakPayloadOff = trakOff + trakHdr
        val trakPayloadEnd = trakOff + trakSize
        if (trakPayloadOff > trakPayloadEnd || trakPayloadEnd > moovBytes.size) return null

        val mdia = findBox(moovBytes, trakPayloadOff, trakPayloadEnd, "mdia") ?: return null
        val mdiaOff = mdia.first
        val mdiaSize = mdia.second

        val mdiaHdr = boxHeaderSize(moovBytes, mdiaOff) ?: return null
        val mdiaPayloadOff = mdiaOff + mdiaHdr
        val mdiaPayloadEnd = mdiaOff + mdiaSize
        if (mdiaPayloadOff > mdiaPayloadEnd || mdiaPayloadEnd > moovBytes.size) return null

        val mdhd = findBox(moovBytes, mdiaPayloadOff, mdiaPayloadEnd, "mdhd") ?: return null
        val mdhdOff = mdhd.first

        val mdhdHdr = boxHeaderSize(moovBytes, mdhdOff) ?: return null
        val mdhdPayloadOff = mdhdOff + mdhdHdr
        if (mdhdPayloadOff + 4 > moovBytes.size) return null

        // mdhd fullbox
        val ver = u8(moovBytes, mdhdPayloadOff)
        val timescaleOff = if (ver != 0) mdhdPayloadOff + 20 else mdhdPayloadOff + 12
        if (timescaleOff + 4 > moovBytes.size) return null
        return be32(moovBytes, timescaleOff)
    }

    /**
     * 解析 moov -> mvex -> trex
     */
    private fun parseTrexFromMoov(moovBytes: ByteArray): Trex? {
        val moov = findBox(moovBytes, 0, moovBytes.size, "moov") ?: return null
        val moovOff = moov.first
        val moovSize = moov.second

        val moovHdr = boxHeaderSize(moovBytes, moovOff) ?: return null
        val moovPayloadOff = moovOff + moovHdr
        val moovPayloadEnd = moovOff + moovSize
        if (moovPayloadOff > moovPayloadEnd || moovPayloadEnd > moovBytes.size) return null

        val mvex = findBox(moovBytes, moovPayloadOff, moovPayloadEnd, "mvex") ?: return null
        val mvexOff = mvex.first
        val mvexSize = mvex.second

        val mvexHdr = boxHeaderSize(moovBytes, mvexOff) ?: return null
        val mvexPayloadOff = mvexOff + mvexHdr
        val mvexPayloadEnd = mvexOff + mvexSize
        if (mvexPayloadOff > mvexPayloadEnd || mvexPayloadEnd > moovBytes.size) return null

        val trex = findBox(moovBytes, mvexPayloadOff, mvexPayloadEnd, "trex") ?: return null
        val trexOff = trex.first

        val trexHdr = boxHeaderSize(moovBytes, trexOff) ?: return null
        val trexPayloadOff = trexOff + trexHdr

        // trex payload layout:
        // version/flags(4) + track_id(4) + default_desc_idx(4) + def_dur(4) + def_size(4) + def_flags(4)
        // => def_dur at +12, def_size at +16, def_flags at +20 (相对 payload 起点)
        val defDurOff = trexPayloadOff + 12
        val defSizeOff = trexPayloadOff + 16
        val defFlagsOff = trexPayloadOff + 20
        if (defFlagsOff + 4 > moovBytes.size) return null

        return Trex(
            defDur = be32(moovBytes, defDurOff),
            defSize = be32(moovBytes, defSizeOff),
            defFlags = be32(moovBytes, defFlagsOff)
        )
    }

    // ----------------- mp4 box helpers -----------------

    private fun u8(b: ByteArray, off: Int): Int = b[off].toInt() and 0xff

    private fun be32(b: ByteArray, off: Int): Int {
        return (u8(b, off) shl 24) or
                (u8(b, off + 1) shl 16) or
                (u8(b, off + 2) shl 8) or
                (u8(b, off + 3))
    }

    private fun be64(b: ByteArray, off: Int): Long {
        var v = 0L
        for (i in 0 until 8) {
            v = (v shl 8) or (b[off + i].toLong() and 0xffL)
        }
        return v
    }

    /**
     * 返回 box header size（8 或 16），如果非法返回 null
     */
    private fun boxHeaderSize(buf: ByteArray, off: Int): Int? {
        if (off + 8 > buf.size) return null
        val s32 = be32(buf, off)
        return if (s32 == 1) {
            if (off + 16 > buf.size) return null
            16
        } else {
            8
        }
    }

    /**
     * 返回 (boxOffset, boxSize)
     * - 支持 size==1 (largesize, 64-bit)
     * - 全程避免 Int 溢出：内部用 Long 判断边界
     */
    private fun findBox(buf: ByteArray, start: Int, end: Int, type: String): Pair<Int, Int>? {
        var o = start
        val e = end.coerceIn(0, buf.size)
        if (o < 0) o = 0
        if (o + 8 > e) return null

        while (o + 8 <= e) {
            val s32 = be32(buf, o)
            val (sizeL, hdr) = if (s32 == 1) {
                if (o + 16 > e) break
                val large = be64(buf, o + 8)
                large to 16
            } else {
                (s32.toLong() and 0xffffffffL) to 8
            }

            if (sizeL < hdr.toLong()) break
            val next = o.toLong() + sizeL
            if (next > e.toLong()) break

            val t = String(buf, o + 4, 4, Charsets.US_ASCII)
            if (t == type) {
                // sizeL 可能 > Int.MAX_VALUE，但正常 MP4 segment 不会那么夸张；
                // 这里做一次安全截断，超出就认为不合法
                if (sizeL > Int.MAX_VALUE.toLong()) return null
                return o to sizeL.toInt()
            }

            o = next.toInt()
        }
        return null
    }
}