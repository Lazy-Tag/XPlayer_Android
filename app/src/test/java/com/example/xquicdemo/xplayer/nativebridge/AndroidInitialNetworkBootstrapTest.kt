package com.example.xquicdemo.xplayer.nativebridge

import org.junit.Assert.assertEquals
import org.junit.Test

class AndroidInitialNetworkBootstrapTest {
    @Test
    fun selectsOneNonVpnInternetHandlePerPhysicalTransport() {
        val selected = AndroidInitialNetworkBootstrap.select(
            listOf(
                candidate(NativeNetworkKind.WIFI, 11, validated = false),
                candidate(NativeNetworkKind.WIFI, 12, validated = true),
                candidate(NativeNetworkKind.CELLULAR, 21, validated = true),
                candidate(NativeNetworkKind.CELLULAR, 22, validated = true, notVpn = false),
            )
        )

        assertEquals(
            listOf(NativeNetworkKind.WIFI to 12L, NativeNetworkKind.CELLULAR to 21L),
            selected.map { it.kind to it.handle },
        )
    }

    @Test
    fun prefersActiveThenValidatedAndNeverUsesOneLogicalHandleTwice() {
        val selected = AndroidInitialNetworkBootstrap.select(
            listOf(
                candidate(NativeNetworkKind.WIFI, 30, validated = true),
                candidate(NativeNetworkKind.WIFI, 31, validated = false, active = true),
                candidate(NativeNetworkKind.CELLULAR, 31, validated = true),
                candidate(NativeNetworkKind.CELLULAR, 32, validated = true),
                candidate(NativeNetworkKind.OTHER, 99, validated = true, active = true),
            )
        )

        assertEquals(
            listOf(NativeNetworkKind.WIFI to 31L, NativeNetworkKind.CELLULAR to 32L),
            selected.map { it.kind to it.handle },
        )
    }

    @Test
    fun rejectsZeroHandleVpnAndNetworksWithoutInternet() {
        val selected = AndroidInitialNetworkBootstrap.select(
            listOf(
                candidate(NativeNetworkKind.WIFI, 0, validated = true),
                candidate(NativeNetworkKind.WIFI, 1, validated = true, notVpn = false),
                candidate(
                    NativeNetworkKind.CELLULAR,
                    2,
                    validated = true,
                    hasInternet = false,
                ),
            )
        )

        assertEquals(emptyList<InitialNetworkCandidate>(), selected)
    }

    private fun candidate(
        kind: NativeNetworkKind,
        handle: Long,
        validated: Boolean,
        active: Boolean = false,
        notVpn: Boolean = true,
        hasInternet: Boolean = true,
    ) = InitialNetworkCandidate(
        kind = kind,
        handle = handle,
        hasInternet = hasInternet,
        notVpn = notVpn,
        validated = validated,
        active = active,
    )
}
