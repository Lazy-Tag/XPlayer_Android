package com.example.xquicdemo.xplayer

interface XPlayerLog {
    fun i(tag: String, msg: String)
    fun e(tag: String, msg: String, tr: Throwable? = null)
}