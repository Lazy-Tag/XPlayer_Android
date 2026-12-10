package com.example.xquicdemo.xplayer.nativebridge

import android.content.Context
import android.net.ConnectivityManager
import android.net.NetworkCapabilities
import android.util.Log
import com.example.xquicdemo.xplayer.diagnostics.XPlayerDiagnosticLog
import com.example.xquicdemo.xplayer.diagnostics.XPlayerLogTags

/** A physical Android network that can be installed before native sends QUIC Initial. */
internal data class InitialNetworkCandidate(
    val kind: NativeNetworkKind,
    val handle: Long,
    val hasInternet: Boolean,
    val notVpn: Boolean,
    val validated: Boolean,
    val active: Boolean,
)

/**
 * Resolves Wi-Fi/cellular handles synchronously before `nativeStart()`.
 *
 * The asynchronous [AndroidNetworkMonitor] remains authoritative for later
 * changes. This bootstrap only closes the startup race where XQUIC used to
 * send its first UDP Initial on the default route before either physical
 * NetworkHandle had reached native.
 */
internal object AndroidInitialNetworkBootstrap {
    fun resolve(context: Context): List<InitialNetworkCandidate> {
        val manager = context.applicationContext
            .getSystemService(Context.CONNECTIVITY_SERVICE) as ConnectivityManager
        val active = runCatching { manager.activeNetwork }.getOrNull()
        val candidates = runCatching { manager.allNetworks.toList() }
            .getOrElse { error ->
                Log.w(
                    XPlayerLogTags.NETWORK,
                    XPlayerDiagnosticLog.event(
                        "network_bootstrap_query_failed",
                        "error" to XPlayerDiagnosticLog.throwable(error),
                    ),
                )
                emptyList()
            }
            .flatMap { network ->
                val capabilities = runCatching { manager.getNetworkCapabilities(network) }
                    .getOrNull() ?: return@flatMap emptyList()
                val handle = network.networkHandle
                buildList {
                    if (capabilities.hasTransport(NetworkCapabilities.TRANSPORT_WIFI)) {
                        add(candidate(NativeNetworkKind.WIFI, handle, network == active, capabilities))
                    }
                    if (capabilities.hasTransport(NetworkCapabilities.TRANSPORT_CELLULAR)) {
                        add(candidate(NativeNetworkKind.CELLULAR, handle, network == active, capabilities))
                    }
                }
            }
        return select(candidates)
    }

    internal fun select(candidates: List<InitialNetworkCandidate>): List<InitialNetworkCandidate> {
        val usable = candidates.filter {
            it.handle != 0L && it.hasInternet && it.notVpn
        }
        val selected = ArrayList<InitialNetworkCandidate>(2)
        listOf(NativeNetworkKind.WIFI, NativeNetworkKind.CELLULAR).forEach { kind ->
            usable.asSequence()
                .filter { it.kind == kind && selected.none { chosen -> chosen.handle == it.handle } }
                .sortedWith(
                    compareByDescending<InitialNetworkCandidate> { it.active }
                        .thenByDescending { it.validated }
                        .thenBy { it.handle.toULong() }
                )
                .firstOrNull()
                ?.let(selected::add)
        }
        return selected
    }

    private fun candidate(
        kind: NativeNetworkKind,
        handle: Long,
        active: Boolean,
        capabilities: NetworkCapabilities,
    ) = InitialNetworkCandidate(
        kind = kind,
        handle = handle,
        hasInternet = capabilities.hasCapability(NetworkCapabilities.NET_CAPABILITY_INTERNET),
        notVpn = capabilities.hasCapability(NetworkCapabilities.NET_CAPABILITY_NOT_VPN) &&
            !capabilities.hasTransport(NetworkCapabilities.TRANSPORT_VPN),
        validated = capabilities.hasCapability(NetworkCapabilities.NET_CAPABILITY_VALIDATED),
        active = active,
    )
}
