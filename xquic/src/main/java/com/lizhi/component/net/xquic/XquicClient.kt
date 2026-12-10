package com.lizhi.component.net.xquic

import android.content.Context
import android.net.ConnectivityManager
import android.net.Network
import android.net.NetworkCapabilities
import android.net.NetworkRequest
import android.os.Build
import android.os.Handler
import android.os.Looper
import android.util.Log
import androidx.annotation.RequiresApi
import androidx.lifecycle.Lifecycle
import androidx.lifecycle.LifecycleEventObserver
import com.lizhi.component.net.xquic.impl.*
import com.lizhi.component.net.xquic.listener.*
import com.lizhi.component.net.xquic.mode.XRequest
import com.lizhi.component.net.xquic.quic.*
import com.lizhi.component.net.xquic.quic.CCType
import com.lizhi.component.net.xquic.utils.XLogUtils
import java.io.IOException
import java.util.*
import java.util.concurrent.CountDownLatch
import java.util.concurrent.TimeUnit

/**
 * 作用: 短链接
 * 作者: yqy
 * 创建日期: 2022/4/1.
 */
open class XquicClient internal constructor(val builder: Builder) {

    /**
     * unit second
     */
    var connectTimeOut: Int = builder.connectTimeOut

    /**
     * unit second
     */
    var readTimeout: Int = builder.readTimeout

    /**
     * unit second TODO 待实现
     */
    var writeTimeout: Int = builder.writeTimeout

    /**
     * unit MILLISECONDS
     */
    var pingInterval: Long = builder.pingInterval

    /**
     * 拥塞算法
     */
    var ccType = builder.ccType

    /**
     * proto version
     */
    var protoVersion: Int = builder.protoVersion

    /**
     * dns
     */
    var dns: XDns? = builder.dns

    /**
     * 是否复用
     */
    var reuse: Boolean = builder.reuse

    /**
     * 是否使用MPQUIC
     */
    var mpquic: Boolean = builder.mpquic

    var reinjection: Int = builder.reinjection

    var mpScheduler: Boolean = builder.mpScheduler

    /**
     * 是否使用ACK任意路径
     */
    var ackAny: Boolean = builder.ackAny

    /**
     * 可用网络接口
     */
    var handlers = builder.handlers

    /**
     * 0RttInfo
     */
    var xRttInfoListener: XRttInfoListener = builder.xRttInfoListener

    /**
     * 协议类型（应用层协议协商（Application-Layer Protocol Negotiation，简称ALPN））
     */
    var alpnType = builder.alpnType
    var alpnName = builder.alpnName

    /**
     * 0: crypto
     * 1: 1:without crypto
     */
    var cryptoFlag = builder.cryptoFlag

    /**
     * request finish flag, 1 for finish.
     */
    var finishFlag = builder.finishFlag

    /**
     * The buffer that accepts data after each request. The default is 512kb.
     * If you already know the return size of back-end data,
     * you can set the corresponding settings to facilitate optimal memory usage
     */
    var maxRecvDataLen = builder.maxRecvDataLen

    /**
     * If the timeout setting of ping return times indicates that the callback will fail
     */
    internal var pingTimeOutCount: Int = 0

    /**
     * 调度器
     */
    private val dispatcher = builder.dispatcher

    /**
     * 拦截器
     */
    private val interceptors = builder.interceptors

    /**
     * 网络拦截器
     */
    private val networkInterceptors = builder.networkInterceptors

    /**
     * 链接管理
     */
    private var xConnectionPool: XConnectionPool? = builder.xConnectionPool

    /**
     * ping listener
     */
    private var pingListener = builder.pingListener

    private var context: Context? = builder.context

    private var handler = Handler(Looper.getMainLooper())

    /**
     * when lifecycle destroy to cancel tag cell
     */
    private val lifecycleEventObserver = LifecycleEventObserver { source, event ->
        if (event == Lifecycle.Event.ON_DESTROY) {
            cancel(source.lifecycle.toString())
        }
    }

    fun newBuilder(): Builder {
        return Builder(this)
    }

    class Builder constructor() {
        internal var connectTimeOut: Int = 30
        internal var readTimeout: Int = 30
        internal var writeTimeout: Int = 0
        internal var pingInterval: Long = 0L
        internal var ccType = CCType.CUBIC
        internal var dns: XDns? = null
        internal var reuse: Boolean = false
        internal var mpquic: Boolean = false
        internal var reinjection: Int = 0
        internal var mpScheduler: Boolean = false
        internal var ackAny: Boolean = false
        internal var handlers = mutableListOf<Pair<String, Long>>()
        internal var dispatcher = XDispatcher(XExecutorService().executorService)
        internal var interceptors = mutableListOf<XInterceptor>()
        internal var networkInterceptors = mutableListOf<XInterceptor>()
        internal var xConnectionPool: XConnectionPool? = null
        internal var xRttInfoListener: XRttInfoListener = XRttInfoCache()
        internal var protoVersion: Int = ProtoVersion.XQC_VERSION_V1
        internal var alpnType = AlpnType.ALPN_H3
        internal var alpnName = "transport"
        internal var cryptoFlag = CryptoFlag.CRYPTO
        internal var finishFlag = FinishFlag.FINISH
        internal var maxRecvDataLen = 512 * 1024
        internal var pingTimeOutCount: Int = 0
        internal var context: Context? = null

        internal var pingListener: XPingListener = object : XPingListener {
            override fun ping(): ByteArray {
                return "ping".toByteArray()
            }

            override fun pong(data: ByteArray?) {
                //XLogUtils.debug("pong callBack= $data")
            }
        }

        internal constructor(xquicClient: XquicClient) : this() {
            connectTimeOut = xquicClient.connectTimeOut
            readTimeout = xquicClient.readTimeout
            writeTimeout = xquicClient.writeTimeout
            pingInterval = xquicClient.pingInterval
            ccType = xquicClient.ccType
            dns = xquicClient.dns
            reuse = xquicClient.reuse
            mpquic = xquicClient.mpquic
            reinjection = xquicClient.reinjection
            mpScheduler = xquicClient.mpScheduler
            ackAny = xquicClient.ackAny
            dispatcher = xquicClient.dispatcher
            interceptors = xquicClient.interceptors
            networkInterceptors = xquicClient.networkInterceptors
            xConnectionPool = xquicClient.xConnectionPool
            pingListener = xquicClient.pingListener
            xRttInfoListener = xquicClient.xRttInfoListener
            cryptoFlag = xquicClient.cryptoFlag
            finishFlag = xquicClient.finishFlag
            maxRecvDataLen = xquicClient.maxRecvDataLen
            context = xquicClient.context
            alpnName = xquicClient.alpnName
        }

        fun build(): XquicClient {
            return XquicClient(this)
        }

        fun connectTimeOut(connectTimeout: Int) = apply {
            this.connectTimeOut = connectTimeout
        }

        fun setReadTimeOut(readTimeout: Int) = apply {
            this.readTimeout = readTimeout
        }

        fun writeTimeout(writeTimeout: Int) = apply {
            this.writeTimeout = writeTimeout
        }

        fun ccType(@CCType.Type ccType: Int) = apply {
            this.ccType = ccType
        }

        fun setProtoVersion(@ProtoVersion.Version version: Int) = apply {
            this.protoVersion = version
        }

        /**
         * if pingInterval>0 send ping
         */
        fun pingInterval(pingInterval: Long, pingTimeOutCount: Int = 0) = apply {
            this.pingInterval = pingInterval
            this.pingTimeOutCount = pingTimeOutCount
        }

        fun setCryptoFlag(@CryptoFlag.Type flag: Int) = apply {
            this.cryptoFlag = flag
        }

        fun setFinishFlag(@FinishFlag.Type flag: Int) = apply {
            this.finishFlag = flag
        }

        fun dns(xDns: XDns) = apply {
            this.dns = xDns
        }

        fun addInterceptor(xInterceptor: XInterceptor) = apply {
            this.interceptors.add(xInterceptor)
        }

        fun addPingListener(pingListener: XPingListener) = apply {
            this.pingListener = pingListener
        }

        fun reuse(isReuse: Boolean) = apply {
            this.reuse = isReuse
        }

        fun mpquic(isMpquic: Boolean) = apply {
            this.mpquic = isMpquic
        }

        fun reinjection(reinjection: Int) = apply {
            this.reinjection = reinjection
        }

        fun mpScheduler(isMpScheduler: Boolean) = apply {
            this.mpScheduler = isMpScheduler
        }

        fun ackAny(isAckAny: Boolean) = apply {
            this.ackAny = isAckAny
        }

        fun handlers(handlerList: MutableList<Pair<String, Long>>) = apply {
            this.handlers= handlerList
        }

        fun setRttInfo(xRttInfoListener: XRttInfoListener) = apply {
            this.xRttInfoListener = xRttInfoListener
        }

        fun setAlpnType(@AlpnType.Type type: Int) = apply {
            this.alpnType = type
        }

        fun setAlpnName(alpnName: String) = apply {
            this.alpnName = alpnName
        }

        fun setMaxRecvDataLen(MaxRecvDataLen: Int) = apply {
            this.maxRecvDataLen = MaxRecvDataLen
        }

        fun addNetworkInterceptor(xInterceptor: XInterceptor) = apply {
            this.networkInterceptors.add(xInterceptor)
        }

        fun setContext(context: Context) = apply {
            this.context = context.applicationContext
            handlers = generateNetworkHandlerList(context)
        }

        fun generateNetworkHandlerList(context: Context): MutableList<Pair<String, Long>> {
            val networkHandlerList = mutableListOf<Pair<String, Long>>()
            val connectivityManager = context.getSystemService(Context.CONNECTIVITY_SERVICE) as ConnectivityManager
            // 为 Wi‑Fi 和 LTE 各准备一个计数，等待两次回调完成
            val latch = CountDownLatch(2)

            // 请求 Wi‑Fi 网络
            val wifiRequest = NetworkRequest.Builder()
                    .addTransportType(NetworkCapabilities.TRANSPORT_WIFI)
                    .addCapability(NetworkCapabilities.NET_CAPABILITY_INTERNET)
                    .build()
            connectivityManager.requestNetwork(wifiRequest, object : ConnectivityManager.NetworkCallback() {
                override fun onAvailable(network: Network) {
                    networkHandlerList.add("Wi-Fi" to network.networkHandle)
                    connectivityManager.unregisterNetworkCallback(this)
                    latch.countDown()
                }

                override fun onUnavailable() {
                    connectivityManager.unregisterNetworkCallback(this)
                    latch.countDown()
                }
            })

            // 请求 LTE（蜂窝）网络
            val cellularRequest = NetworkRequest.Builder()
                    .addTransportType(NetworkCapabilities.TRANSPORT_CELLULAR)
                    .addCapability(NetworkCapabilities.NET_CAPABILITY_INTERNET)
                    .build()
            connectivityManager.requestNetwork(cellularRequest, object : ConnectivityManager.NetworkCallback() {
                override fun onAvailable(network: Network) {
                    // 可根据需要判断 VALIDATED 能力，这里示例中加入该判断
                    networkHandlerList.add("LTE" to network.networkHandle)
                    latch.countDown()
                }

                override fun onUnavailable() {
                    connectivityManager.unregisterNetworkCallback(this)
                    latch.countDown()
                }
            })

            // 阻塞等待回调，最多等待 3 秒
            latch.await(3, TimeUnit.SECONDS)
            return networkHandlerList
        }
    }

    fun newCall(xRequest: XRequest): XCall {
        /**
         * add lifecycleEventObserver to cancel cell when it is not end
         */
        xRequest.life?.get()?.lifecycle?.let {
            val tag = xRequest.life?.get()?.lifecycle.toString()//use lifecycle to be tag
            xRequest.builder.tag(tag, tag)
            handler.post {
                it.addObserver(lifecycleEventObserver)
            }
        }
        return XRealCall(this, xRequest)
    }

    fun dispatcher(): XDispatcher {
        return dispatcher
    }

    fun connectionPool(): XConnectionPool {
        if (xConnectionPool == null) {//new a connection pool
            xConnectionPool = XConnectionPool()
            builder.xConnectionPool = xConnectionPool
        }
        return xConnectionPool!!
    }

    /**
     * new webSocket
     * 建议不直接使用该函数，使用XquicClient短链接，并将复用打开，内部也是使用了XRealWebSocket来实现
     */
    fun newWebSocket(xRequest: XRequest, listener: XWebSocketListener): XRealWebSocket {
        val xRealWebSocket =
            XRealWebSocket(
                xRequest,
                listener,
                xRttInfoListener,
                Random(),
                pingInterval,
                pingListener,
                pingTimeOutCount
            )
        xRealWebSocket.connect(this)
        this.context?.let {
            xRealWebSocket.setContext(it)
        }
        return xRealWebSocket
    }

    /**
     * register network change callback
     */
    private fun registerNetwork(context: Context) {
        XLogUtils.debug("registerNetwork")
        val connectivityManager = context.getSystemService(Context.CONNECTIVITY_SERVICE) as ConnectivityManager
        // 创建一个网络请求，要求具备互联网能力
        val request = NetworkRequest.Builder()
                .addCapability(NetworkCapabilities.NET_CAPABILITY_INTERNET)
                .build()
        connectivityManager.registerNetworkCallback(request, object : ConnectivityManager.NetworkCallback() {
            override fun onAvailable(network: Network) {
                super.onAvailable(network)
                val networkCapabilities = connectivityManager.getNetworkCapabilities(network)
                val networkType = when {
                    networkCapabilities?.hasTransport(NetworkCapabilities.TRANSPORT_WIFI) == true -> "Wi-Fi"
                    networkCapabilities?.hasTransport(NetworkCapabilities.TRANSPORT_CELLULAR) == true -> "Cellular"
                    else -> "Other"
                }
                XLogUtils.debug("Network available: type=$networkType, handler=$handler")
            }
            override fun onLost(network: Network) {
                super.onLost(network)
                val networkCapabilities = connectivityManager.getNetworkCapabilities(network)
                val networkType = when {
                    networkCapabilities?.hasTransport(NetworkCapabilities.TRANSPORT_WIFI) == true -> "Wi-Fi"
                    networkCapabilities?.hasTransport(NetworkCapabilities.TRANSPORT_CELLULAR) == true -> "Cellular"
                    else -> "Other"
                }
                XLogUtils.debug("Network lost: type=$networkType, handler=$handler")
            }
        })
    }

    /**
     * cancel by tag
     */
    fun cancel(tag: String) {
        dispatcher.cancel(tag)
    }

    /**
     * close the connect：Effective in the case of reuse
     */
    fun close(url: String, code: Int = 0, reason: String? = null) {
        connectionPool().get(url)?.close(code, reason)
    }

}