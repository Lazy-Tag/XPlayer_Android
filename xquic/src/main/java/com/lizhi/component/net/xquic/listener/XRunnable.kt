package com.lizhi.component.net.xquic.listener

import java.util.concurrent.ExecutorService

interface XRunnable {
    fun updateQoE(streamSize: Int, vids: IntArray, ws: IntArray)
    fun executeOn(executorService: ExecutorService?)
    fun execute()
    fun url(): String
    fun get(): XCall
    fun cancel()
}