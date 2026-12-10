package com.example.xquicdemo.xplayer.util

object UrlUtil {

    /**
     * 类似 C 的 xqc_replace_path: 保留最后一个 '/' 之前的 prefix，把后面替换为 newFilename
     * 例: base="https://a/b/c.mpd", new="v1.mp4" -> "https://a/b/v1.mp4"
     */
    fun replacePath(baseUrl: String, newFilename: String): String {
        val idx = baseUrl.lastIndexOf('/')
        val prefix = if (idx >= 0) baseUrl.substring(0, idx + 1) else ""
        return prefix + newFilename
    }

    /**
     * 你现在明确：所有 video file 都在 BASE_URL 下
     * full = BASE_URL + repBaseUrl
     */
    fun joinBase(baseUrl: String, rel: String): String {
        val b = if (baseUrl.endsWith("/")) baseUrl else "$baseUrl/"
        val r = if (rel.startsWith("/")) rel.substring(1) else rel
        return b + r
    }
}