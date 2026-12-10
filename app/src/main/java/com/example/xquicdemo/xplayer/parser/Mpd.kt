package com.example.xquicdemo.xplayer.parser

import com.example.xquicdemo.xplayer.parser.mp4.Mp4Box

/**
 * MPD 数据模型（对齐 C 版 xqc_mpd.h）
 *
 * C:
 *   xqc_mpd_ctx_t
 *     - media_presentation_duration
 *     - periods[]
 *   xqc_mpd_period_t
 *     - id
 *     - adaptation_sets[]
 *   xqc_mpd_adaptation_set_t
 *     - id
 *     - representations[]
 *   xqc_mpd_representation_t
 *     - id, bandwidth, codecs, mime_type, sar, width, height
 *     - base_url
 *     - index_chunk, timescale, init_chunk
 *     - init_buffer (Android侧用 initIndexBytes 代替)
 *     - ranges (Android侧生成 bytes=begin-end)
 */
data class Mpd(
    /** 对应 MPD@mediaPresentationDuration，例如 "PT30S" */
    var mediaPresentationDuration: String = "",

    /** Period 列表 */
    val periods: MutableList<MpdPeriod> = mutableListOf()
)

data class MpdPeriod(
    val id: String = "",
    val adaptationSets: MutableList<MpdAdaptationSet> = mutableListOf()
)

data class MpdAdaptationSet(
    val id: String = "",
    val representations: MutableList<MpdRepresentation> = mutableListOf()
)

data class MpdRepresentation(
    var id: String = "",
    var bandwidth: Long = 0L,      // C: long bandwidth
    var codecs: String = "",
    var mimeType: String = "",
    var sar: String = "",
    var width: Int = 0,
    var height: Int = 0,

    /** <BaseURL>xxx.mp4</BaseURL> */
    var baseUrl: String = "",

    /** SegmentBase@indexRange，形如 "123-456" */
    var indexChunk: String = "",

    /** SegmentBase@timescale */
    var timescale: Int = 0,

    /** SegmentBase/Initialization@range，形如 "0-999" */
    var initChunk: String = "",

    // ----------------------------
    // Android / XPlayer 扩展字段
    // ----------------------------

    /**
     * 你在 VIDEO_INIT 时拉的 init+index 的原始 bytes（range=init_s-index_e）
     * 对齐 C 版 rep->init_buffer.data（只是我们 Android 侧直接存 byte[]）
     */
    var initIndexBytes: ByteArray? = null,

    /**
     * 由 sidx 生成的 chunk ranges：每个元素形如 "bytes=begin-end"
     * 对齐 C 版 rep->ranges.chunks
     */
    var ranges: List<String> = emptyList(),

    var mp4Roots: List<Mp4Box>? = null,
    var moov: Mp4Box? = null,

    var moovBytes: ByteArray? = null
)
