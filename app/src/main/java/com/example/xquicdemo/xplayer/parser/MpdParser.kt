package com.example.xquicdemo.xplayer.parser

import org.xmlpull.v1.XmlPullParser
import org.xmlpull.v1.XmlPullParserFactory
import java.io.ByteArrayInputStream

object MpdParser {

    fun parse(content: ByteArray): Mpd? {
        if (content.isEmpty()) return null

        val factory = XmlPullParserFactory.newInstance().apply { isNamespaceAware = true }
        val parser = factory.newPullParser()

        ByteArrayInputStream(content).use { ins ->
            parser.setInput(ins, "UTF-8")

            var event = parser.eventType

            var mpd: Mpd? = null
            var curPeriod: MpdPeriod? = null
            var curAset: MpdAdaptationSet? = null
            var curRep: MpdRepresentation? = null

            var inBaseUrl = false
            var baseUrlText: StringBuilder? = null
            var inSegmentBase = false

            while (event != XmlPullParser.END_DOCUMENT) {
                when (event) {
                    XmlPullParser.START_TAG -> {
                        when (parser.name) {
                            "MPD" -> {
                                mpd = Mpd()
                                mpd.mediaPresentationDuration =
                                    parser.getAttributeValue(null, "mediaPresentationDuration") ?: ""
                            }
                            "Period" -> {
                                val p = MpdPeriod(id = parser.getAttributeValue(null, "id") ?: "")
                                mpd?.periods?.add(p)
                                curPeriod = p
                            }
                            "AdaptationSet" -> {
                                val a = MpdAdaptationSet(id = parser.getAttributeValue(null, "id") ?: "")
                                curPeriod?.adaptationSets?.add(a)
                                curAset = a
                            }
                            "Representation" -> {
                                val r = MpdRepresentation()
                                r.id = parser.getAttributeValue(null, "id") ?: ""
                                r.bandwidth = (parser.getAttributeValue(null, "bandwidth") ?: "0").toLongOrNull() ?: 0L
                                r.codecs = parser.getAttributeValue(null, "codecs") ?: ""
                                r.mimeType = parser.getAttributeValue(null, "mimeType") ?: ""
                                r.sar = parser.getAttributeValue(null, "sar") ?: ""
                                r.width = (parser.getAttributeValue(null, "width") ?: "0").toIntOrNull() ?: 0
                                r.height = (parser.getAttributeValue(null, "height") ?: "0").toIntOrNull() ?: 0
                                curAset?.representations?.add(r)
                                curRep = r
                            }
                            "BaseURL" -> {
                                inBaseUrl = true
                                baseUrlText = StringBuilder()
                            }
                            "SegmentBase" -> {
                                inSegmentBase = true
                                curRep?.apply {
                                    indexChunk = parser.getAttributeValue(null, "indexRange") ?: indexChunk
                                    timescale = (parser.getAttributeValue(null, "timescale") ?: "0").toIntOrNull() ?: timescale
                                }
                            }
                            "Initialization" -> {
                                if (inSegmentBase) {
                                    curRep?.initChunk = parser.getAttributeValue(null, "range") ?: (curRep?.initChunk ?: "")
                                }
                            }
                        }
                    }

                    XmlPullParser.TEXT -> {
                        if (inBaseUrl) baseUrlText?.append(parser.text ?: "")
                    }

                    XmlPullParser.END_TAG -> {
                        when (parser.name) {
                            "BaseURL" -> {
                                inBaseUrl = false
                                val t = baseUrlText?.toString()?.trim().orEmpty()
                                if (t.isNotEmpty()) curRep?.baseUrl = t
                                baseUrlText = null
                            }
                            "SegmentBase" -> inSegmentBase = false
                            "Representation" -> curRep = null
                            "AdaptationSet" -> curAset = null
                            "Period" -> curPeriod = null
                        }
                    }
                }
                event = parser.next()
            }
            return mpd
        }
    }
}