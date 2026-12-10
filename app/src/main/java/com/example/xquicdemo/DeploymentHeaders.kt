package com.example.xquicdemo

import com.lizhi.component.net.xquic.mode.XRequest

internal val deploymentHeaders: Map<String, String> = buildMap {
    if (BuildConfig.XPLAYER_TENANT_ID.isNotBlank()) put("tenantId", BuildConfig.XPLAYER_TENANT_ID)
    if (BuildConfig.XPLAYER_CLIENT_ID.isNotBlank()) put("clientId", BuildConfig.XPLAYER_CLIENT_ID)
}

internal fun XRequest.Builder.withDeploymentHeaders() = apply {
    for ((name, value) in deploymentHeaders) addHeader(name, value)
}
