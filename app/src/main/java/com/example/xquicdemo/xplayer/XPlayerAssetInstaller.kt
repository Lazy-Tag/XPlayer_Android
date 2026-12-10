package com.example.xquicdemo.xplayer

import android.content.Context
import java.io.File
import java.io.IOException
import java.security.MessageDigest

/** Extracts compressed model assets to a versioned, native-readable directory. */
object XPlayerAssetInstaller {
    private const val PER_VIDEO_ASSET_DIRECTORY = "switch_models"
    private const val GLOBAL_ASSET_DIRECTORY = "switch_models_global"
    private const val GAMORA_ASSET_DIRECTORY = "gamora"
    private const val GAMORA_POLICY_FILE = "policy_v1.xgp"
    private const val INSTALL_DIRECTORY = "xplayer/models-v3"
    private const val MARKER_FILE = ".asset-digest"
    private const val INSTALL_FORMAT = "prebuilt-global-gamora-v1"
    internal const val EXPECTED_ASSET_DIGEST =
        "cbe340b3925c7234979887d78d8f4b9198b1ebca96ab585ecbf93509fb5b7fa3"
    internal const val EXPECTED_GAMORA_POLICY_DIGEST =
        "951559e7359500c8851f75953a86524f6e60d21a3d7f5c80ed3717b304df2799"
    private const val EXPECTED_PER_VIDEO_MODEL_COUNT = 100
    private const val GLOBAL_DIRECTORY = "global"
    private const val GLOBAL_FILE = "video_global.txt"
    private val PER_VIDEO_MODEL = Regex("video_[0-9]+\\.txt")

    @Synchronized
    @Throws(IOException::class)
    fun installSwitchModels(context: Context): File {
        val perVideoNames = context.assets.list(PER_VIDEO_ASSET_DIRECTORY)
            ?.filter { it.isNotBlank() }
            ?.sorted()
            .orEmpty()
        if (perVideoNames.size != EXPECTED_PER_VIDEO_MODEL_COUNT ||
            perVideoNames.any { !PER_VIDEO_MODEL.matches(it) }
        ) {
            throw IOException(
                "Expected $EXPECTED_PER_VIDEO_MODEL_COUNT per-video models, " +
                    "found ${perVideoNames.size}",
            )
        }
        val globalNames = context.assets.list(GLOBAL_ASSET_DIRECTORY)
            ?.filter { it.isNotBlank() }
            ?.sorted()
            .orEmpty()
        if (globalNames != listOf(GLOBAL_FILE)) {
            throw IOException(
                "Expected only $GLOBAL_ASSET_DIRECTORY/$GLOBAL_FILE, found $globalNames",
            )
        }
        val gamoraNames = context.assets.list(GAMORA_ASSET_DIRECTORY)
            ?.filter { it.isNotBlank() }
            ?.sorted()
            .orEmpty()
        if (gamoraNames != listOf(GAMORA_POLICY_FILE)) {
            throw IOException(
                "Expected only $GAMORA_ASSET_DIRECTORY/$GAMORA_POLICY_FILE, " +
                    "found $gamoraNames",
            )
        }

        val destination = File(context.filesDir, INSTALL_DIRECTORY)
        val marker = File(destination, MARKER_FILE)
        val globalModel = File(File(destination, GLOBAL_DIRECTORY), GLOBAL_FILE)
        val gamoraPolicy = File(File(destination, GAMORA_ASSET_DIRECTORY), GAMORA_POLICY_FILE)
        if (destination.isDirectory && globalModel.isFile && globalModel.length() > 0L &&
            gamoraPolicy.isFile && gamoraPolicy.sha256OrNull() == EXPECTED_GAMORA_POLICY_DIGEST &&
            perVideoNames.all { File(destination, it).isFile } &&
            marker.readTextOrNull() == EXPECTED_ASSET_DIGEST
        ) {
            return destination
        }

        val staging = File(destination.parentFile, "${destination.name}.staging")
        if (staging.exists() && !staging.deleteRecursively()) {
            throw IOException("Unable to clear stale asset staging directory")
        }
        if (!staging.mkdirs()) throw IOException("Unable to create $staging")

        val digest = MessageDigest.getInstance("SHA-256")
        digest.update(INSTALL_FORMAT.toByteArray(Charsets.UTF_8))

        fun copyAndDigestAsset(assetPath: String, output: File) {
            val parent = output.parentFile
            if (parent != null && !parent.isDirectory && !parent.mkdirs()) {
                throw IOException("Unable to create $parent")
            }
            digest.update(assetPath.toByteArray(Charsets.UTF_8))
            context.assets.open(assetPath).use { input ->
                output.outputStream().buffered().use { sink ->
                    val buffer = ByteArray(DEFAULT_BUFFER_SIZE)
                    while (true) {
                        val count = input.read(buffer)
                        if (count < 0) break
                        sink.write(buffer, 0, count)
                        digest.update(buffer, 0, count)
                    }
                }
            }
        }

        try {
            perVideoNames.forEach { name ->
                copyAndDigestAsset("$PER_VIDEO_ASSET_DIRECTORY/$name", File(staging, name))
            }
            copyAndDigestAsset(
                "$GLOBAL_ASSET_DIRECTORY/$GLOBAL_FILE",
                File(File(staging, GLOBAL_DIRECTORY), GLOBAL_FILE),
            )
            copyAndDigestAsset(
                "$GAMORA_ASSET_DIRECTORY/$GAMORA_POLICY_FILE",
                File(File(staging, GAMORA_ASSET_DIRECTORY), GAMORA_POLICY_FILE),
            )
            val actualDigest = digest.digest().joinToString("") { "%02x".format(it) }
            if (actualDigest != EXPECTED_ASSET_DIGEST) {
                throw IOException(
                    "Packaged switch model digest mismatch: expected " +
                        "$EXPECTED_ASSET_DIGEST, found $actualDigest",
                )
            }
            File(staging, MARKER_FILE).writeText(EXPECTED_ASSET_DIGEST)
            if (destination.exists() && !destination.deleteRecursively()) {
                throw IOException("Unable to replace stale $destination")
            }
            if (!staging.renameTo(destination)) {
                throw IOException("Unable to atomically install switch models")
            }
        } catch (error: Throwable) {
            staging.deleteRecursively()
            throw error
        }
        return destination
    }

    /**
     * Simulation samples one of the original per-video models. Interactive
     * playback instead uses the count-weighted global distribution packaged in
     * assets. The global file is generated offline by
     * scripts/generate_xplayer_global_switch_model.py, so startup only verifies
     * and copies bytes instead of parsing the complete corpus.
     */
    fun directoryForMode(installedRoot: File, playbackMode: PlaybackMode): File {
        val selected = if (playbackMode == PlaybackMode.INTERACTIVE_PLAYER) {
            File(installedRoot, GLOBAL_DIRECTORY)
        } else {
            installedRoot
        }
        require(File(selected, if (selected == installedRoot) {
            installedRoot.listFiles()
                ?.firstOrNull { PER_VIDEO_MODEL.matches(it.name) }
                ?.name.orEmpty()
        } else {
            GLOBAL_FILE
        }).isFile) {
            "Switch model directory is incomplete: $selected"
        }
        return selected
    }

    fun gamoraPolicyFile(installedRoot: File): File {
        val policy = File(File(installedRoot, GAMORA_ASSET_DIRECTORY), GAMORA_POLICY_FILE)
        require(policy.isFile && policy.sha256OrNull() == EXPECTED_GAMORA_POLICY_DIGEST) {
            "Gamora policy asset is missing or corrupt: $policy"
        }
        return policy
    }

    private fun File.readTextOrNull(): String? = try {
        if (isFile) readText().trim() else null
    } catch (_: IOException) {
        null
    }

    private fun File.sha256OrNull(): String? = try {
        if (!isFile) {
            null
        } else {
            val digest = MessageDigest.getInstance("SHA-256")
            inputStream().buffered().use { input ->
                val buffer = ByteArray(DEFAULT_BUFFER_SIZE)
                while (true) {
                    val count = input.read(buffer)
                    if (count < 0) break
                    digest.update(buffer, 0, count)
                }
            }
            digest.digest().joinToString("") { "%02x".format(it) }
        }
    } catch (_: IOException) {
        null
    }
}
