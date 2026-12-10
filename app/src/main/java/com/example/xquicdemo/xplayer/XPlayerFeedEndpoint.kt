package com.example.xquicdemo.xplayer

import java.net.URI

/** User-editable feed endpoint split into an HTTPS server authority and path. */
data class XPlayerFeedEndpoint(
    val serverAuthority: String,
    val playlistPath: String,
    val url: String,
) {
    companion object {
        private const val HTTPS_DEFAULT_PORT = 443

        fun fromUrl(endpoint: String): XPlayerFeedEndpoint {
            val uri = parseAbsoluteHttps(endpoint)
            require(uri.rawQuery == null && uri.rawFragment == null) {
                "playlist endpoint must not contain a query or fragment"
            }
            val path = uri.rawPath?.takeIf { it.startsWith("/") && it.length > 1 }
                ?: throw IllegalArgumentException("playlist endpoint must contain an absolute path")
            val port = effectivePort(uri)
            val authority = formatHost(uri.host) + ":$port"
            return XPlayerFeedEndpoint(authority, path, build(authority, path).url)
        }

        fun build(serverAuthority: String, playlistPath: String): XPlayerFeedEndpoint {
            val authority = serverAuthority.trim()
            require(authority.isNotEmpty()) { "server IP/domain and port are required" }
            require(authority.none(Char::isWhitespace)) {
                "server IP/domain and port must not contain whitespace"
            }
            require(!authority.contains("://") &&
                authority.none { it == '/' || it == '?' || it == '#' || it == '@' }
            ) {
                "enter only server IP/domain and port, without scheme or path"
            }

            val server = parseAbsoluteHttps("https://$authority")
            require(server.rawPath.isNullOrEmpty() && server.rawQuery == null &&
                server.rawFragment == null && server.rawUserInfo == null
            ) {
                "server field must contain only IP/domain and port"
            }
            val port = effectivePort(server)

            val path = playlistPath.trim()
            require(path.startsWith("/") && !path.startsWith("//")) {
                "playlist path must start with a single /"
            }
            require(path.length > 1 && path.none(Char::isWhitespace)) {
                "playlist path must be non-empty and contain no whitespace"
            }
            val pathUri = URI(path)
            require(pathUri.scheme == null && pathUri.rawAuthority == null &&
                pathUri.rawQuery == null && pathUri.rawFragment == null
            ) {
                "playlist path must not contain an authority, query, or fragment"
            }
            require(pathUri.normalize().rawPath == pathUri.rawPath) {
                "playlist path must not contain . or .. segments"
            }

            val normalizedAuthority = formatHost(server.host) + ":$port"
            val endpoint = URI(
                "https",
                null,
                server.host,
                port,
                pathUri.rawPath,
                null,
                null,
            ).toASCIIString()
            return XPlayerFeedEndpoint(normalizedAuthority, pathUri.rawPath, endpoint)
        }

        private fun parseAbsoluteHttps(value: String): URI {
            val uri = try {
                URI(value.trim())
            } catch (error: Exception) {
                throw IllegalArgumentException("invalid HTTPS endpoint", error)
            }
            require(uri.scheme.equals("https", ignoreCase = true) &&
                !uri.host.isNullOrBlank() && uri.rawUserInfo == null
            ) {
                "playlist endpoint must be an absolute HTTPS URL without credentials"
            }
            require(uri.port == -1 || uri.port in 1..65535) {
                "server port must be in 1..65535"
            }
            return uri
        }

        private fun effectivePort(uri: URI): Int =
            if (uri.port == -1) HTTPS_DEFAULT_PORT else uri.port

        private fun formatHost(host: String): String =
            if (host.contains(':') && !(host.startsWith("[") && host.endsWith("]"))) {
                "[$host]"
            } else {
                host
            }
    }
}
