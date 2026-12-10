package com.example.xquicdemo.xplayer.nativebridge

import android.content.Context
import android.net.ConnectivityManager
import android.net.LinkProperties
import android.net.Network
import android.net.NetworkCapabilities
import android.net.NetworkRequest
import android.util.Log
import com.example.xquicdemo.xplayer.diagnostics.DiagnosticChangeGate
import com.example.xquicdemo.xplayer.diagnostics.XPlayerDiagnosticLog
import com.example.xquicdemo.xplayer.diagnostics.XPlayerLogTags
import java.io.Closeable
import java.util.concurrent.ConcurrentHashMap
import java.util.concurrent.atomic.AtomicBoolean

/** Publishes 64-bit Android NetworkHandles for Wi-Fi and cellular paths. */
class AndroidNetworkMonitor(
    context: Context,
    private val facade: NativeXPlayerFacade,
    private val diagnosticSessionId: Long,
    private val onError: (Throwable) -> Unit,
) : Closeable {
    private val connectivityManager =
        context.applicationContext.getSystemService(Context.CONNECTIVITY_SERVICE)
            as ConnectivityManager
    private val closed = AtomicBoolean(false)
    private val activeNetworks = ConcurrentHashMap<NativeNetworkKind, Network>()
    private val callbacks = mutableListOf<ConnectivityManager.NetworkCallback>()
    private val changeGate = DiagnosticChangeGate()

    fun start() {
        check(!closed.get()) { "network monitor is closed" }
        if (callbacks.isNotEmpty()) {
            log("monitor_start_skipped", "reason" to "already_started", "callbacks" to callbacks.size)
            return
        }
        log("monitor_start", "requestKinds" to "WIFI,CELLULAR", "vpnRequested" to false)
        register(NetworkCapabilities.TRANSPORT_WIFI, NativeNetworkKind.WIFI)
        register(NetworkCapabilities.TRANSPORT_CELLULAR, NativeNetworkKind.CELLULAR)
    }

    private fun register(transport: Int, kind: NativeNetworkKind) {
        val callback = object : ConnectivityManager.NetworkCallback() {
            override fun onAvailable(network: Network) {
                if (closed.get()) return
                val previous = activeNetworks.put(kind, network)
                val handle = network.networkHandle
                log(
                    "network_available",
                    "kind" to kind.name,
                    "handle" to XPlayerDiagnosticLog.networkHandle(handle),
                    "replacedHandle" to previous?.networkHandle?.let(XPlayerDiagnosticLog::networkHandle),
                    "replaced" to (previous != null && previous != network),
                )
                publish(kind, true, handle)
            }

            override fun onCapabilitiesChanged(
                network: Network,
                capabilities: NetworkCapabilities,
            ) {
                if (closed.get()) return
                logCapabilities(kind, network, capabilities)
            }

            override fun onLinkPropertiesChanged(network: Network, linkProperties: LinkProperties) {
                if (closed.get()) return
                logLinkProperties(kind, network, linkProperties)
            }

            override fun onBlockedStatusChanged(network: Network, blocked: Boolean) {
                if (closed.get()) return
                val handle = network.networkHandle
                val message = message(
                    "network_blocked",
                    "kind" to kind.name,
                    "handle" to XPlayerDiagnosticLog.networkHandle(handle),
                    "blocked" to blocked,
                    "selected" to (activeNetworks[kind] == network),
                )
                if (changeGate.shouldLog("blocked:${kind.name}:$handle", message)) {
                    Log.i(XPlayerLogTags.NETWORK, message)
                }
            }

            override fun onLosing(network: Network, maxMsToLive: Int) {
                if (closed.get()) return
                log(
                    "network_losing",
                    "kind" to kind.name,
                    "handle" to XPlayerDiagnosticLog.networkHandle(network.networkHandle),
                    "maxMsToLive" to maxMsToLive,
                    "selected" to (activeNetworks[kind] == network),
                )
            }

            override fun onLost(network: Network) {
                if (closed.get()) return
                val handle = network.networkHandle
                val wasSelected = activeNetworks.remove(kind, network)
                log(
                    "network_lost",
                    "kind" to kind.name,
                    "handle" to XPlayerDiagnosticLog.networkHandle(handle),
                    "wasSelected" to wasSelected,
                    "remainingSelectedHandle" to activeNetworks[kind]?.networkHandle
                        ?.let(XPlayerDiagnosticLog::networkHandle),
                )
                clearSnapshots(kind, handle)
                if (wasSelected) publish(kind, false, 0L)
            }

            override fun onUnavailable() {
                if (closed.get()) return
                log("network_request_unavailable", "kind" to kind.name)
            }
        }
        val request = NetworkRequest.Builder()
            .addCapability(NetworkCapabilities.NET_CAPABILITY_INTERNET)
            .addTransportType(transport)
            .build()
        try {
            connectivityManager.registerNetworkCallback(request, callback)
            callbacks += callback
            log(
                "network_callback_registered",
                "kind" to kind.name,
                "transport" to transportName(transport),
                "internetRequired" to true,
                "notVpnImplicit" to true,
            )
        } catch (error: Throwable) {
            reportError("network_callback_register_failed", kind, error)
        }
    }

    private fun publish(kind: NativeNetworkKind, available: Boolean, handle: Long) {
        try {
            facade.updateNetwork(kind, available, handle)
            log(
                "network_publish",
                "kind" to kind.name,
                "available" to available,
                "handle" to XPlayerDiagnosticLog.networkHandle(handle),
                "result" to "accepted",
            )
        } catch (error: Throwable) {
            reportError("network_publish_failed", kind, error, handle)
        }
    }

    private fun logCapabilities(
        kind: NativeNetworkKind,
        network: Network,
        capabilities: NetworkCapabilities,
    ) {
        val handle = network.networkHandle
        val message = message(
            "network_capabilities",
            "kind" to kind.name,
            "handle" to XPlayerDiagnosticLog.networkHandle(handle),
            "selected" to (activeNetworks[kind] == network),
            "transports" to transportNames(capabilities),
            "internet" to capabilities.hasCapability(NetworkCapabilities.NET_CAPABILITY_INTERNET),
            "validated" to capabilities.hasCapability(NetworkCapabilities.NET_CAPABILITY_VALIDATED),
            "captivePortal" to capabilities.hasCapability(NetworkCapabilities.NET_CAPABILITY_CAPTIVE_PORTAL),
            "notVpn" to capabilities.hasCapability(NetworkCapabilities.NET_CAPABILITY_NOT_VPN),
            "trusted" to capabilities.hasCapability(NetworkCapabilities.NET_CAPABILITY_TRUSTED),
            "notMetered" to capabilities.hasCapability(NetworkCapabilities.NET_CAPABILITY_NOT_METERED),
            "notRoaming" to capabilities.hasCapability(NetworkCapabilities.NET_CAPABILITY_NOT_ROAMING),
            "notSuspended" to capabilities.hasCapability(NetworkCapabilities.NET_CAPABILITY_NOT_SUSPENDED),
        )
        if (changeGate.shouldLog("capabilities:${kind.name}:$handle", message)) {
            Log.i(XPlayerLogTags.NETWORK, message)
        }
    }

    private fun logLinkProperties(
        kind: NativeNetworkKind,
        network: Network,
        linkProperties: LinkProperties,
    ) {
        val handle = network.networkHandle
        val addresses = linkProperties.linkAddresses.map { it.toString() }.sorted()
        val dnsServers = linkProperties.dnsServers.mapNotNull { it.hostAddress }.sorted()
        val message = message(
            "network_link",
            "kind" to kind.name,
            "handle" to XPlayerDiagnosticLog.networkHandle(handle),
            "selected" to (activeNetworks[kind] == network),
            "interface" to linkProperties.interfaceName,
            "addresses" to boundedList(addresses),
            "dns" to boundedList(dnsServers),
            "mtu" to linkProperties.mtu,
            "routeCount" to linkProperties.routes.size,
        )
        if (changeGate.shouldLog("link:${kind.name}:$handle", message)) {
            Log.i(XPlayerLogTags.NETWORK, message)
        }
    }

    private fun clearSnapshots(kind: NativeNetworkKind, handle: Long) {
        val prefix = "${kind.name}:$handle"
        changeGate.remove("capabilities:$prefix")
        changeGate.remove("link:$prefix")
        changeGate.remove("blocked:$prefix")
    }

    private fun transportNames(capabilities: NetworkCapabilities): String = listOf(
        NetworkCapabilities.TRANSPORT_WIFI to "WIFI",
        NetworkCapabilities.TRANSPORT_CELLULAR to "CELLULAR",
        NetworkCapabilities.TRANSPORT_VPN to "VPN",
        NetworkCapabilities.TRANSPORT_ETHERNET to "ETHERNET",
        NetworkCapabilities.TRANSPORT_BLUETOOTH to "BLUETOOTH",
        NetworkCapabilities.TRANSPORT_WIFI_AWARE to "WIFI_AWARE",
        NetworkCapabilities.TRANSPORT_LOWPAN to "LOWPAN",
        NetworkCapabilities.TRANSPORT_USB to "USB",
    ).filter { (transport, _) -> capabilities.hasTransport(transport) }
        .joinToString(",") { (_, name) -> name }
        .ifBlank { "NONE" }

    private fun transportName(transport: Int): String = when (transport) {
        NetworkCapabilities.TRANSPORT_WIFI -> "WIFI"
        NetworkCapabilities.TRANSPORT_CELLULAR -> "CELLULAR"
        else -> transport.toString()
    }

    private fun boundedList(values: List<String>, limit: Int = 8): String {
        if (values.size <= limit) return values.joinToString(",")
        return values.take(limit).joinToString(",") + ",…(+${values.size - limit})"
    }

    private fun reportError(
        event: String,
        kind: NativeNetworkKind,
        error: Throwable,
        handle: Long? = null,
    ) {
        Log.e(
            XPlayerLogTags.NETWORK,
            message(
                event,
                "kind" to kind.name,
                "handle" to handle?.let(XPlayerDiagnosticLog::networkHandle),
                "error" to XPlayerDiagnosticLog.throwable(error),
            ),
        )
        runCatching { onError(error) }.onFailure { callbackError ->
            Log.e(
                XPlayerLogTags.NETWORK,
                message(
                    "network_error_callback_failed",
                    "error" to XPlayerDiagnosticLog.throwable(callbackError),
                ),
            )
        }
    }

    private fun log(event: String, vararg fields: Pair<String, Any?>) {
        Log.i(XPlayerLogTags.NETWORK, message(event, *fields))
    }

    private fun message(event: String, vararg fields: Pair<String, Any?>): String =
        XPlayerDiagnosticLog.event(event, "session" to diagnosticSessionId, *fields)

    override fun close() {
        if (!closed.compareAndSet(false, true)) return
        log(
            "monitor_close",
            "callbacks" to callbacks.size,
            "selectedNetworks" to activeNetworks.size,
        )
        callbacks.forEach { callback ->
            try {
                connectivityManager.unregisterNetworkCallback(callback)
            } catch (error: Throwable) {
                Log.w(
                    XPlayerLogTags.NETWORK,
                    message(
                        "network_callback_unregister_failed",
                        "error" to XPlayerDiagnosticLog.throwable(error),
                    ),
                )
            }
        }
        callbacks.clear()
        activeNetworks.clear()
        changeGate.clear()
        log("monitor_closed")
    }
}
