package com.example.xquicdemo.xplayer

import org.junit.Assert.assertEquals
import org.junit.Assert.assertSame
import org.junit.Rule
import org.junit.Test
import org.junit.rules.TemporaryFolder
import java.io.File
import java.security.MessageDigest

class XPlayerAssetInstallerTest {
    @get:Rule
    val temporaryFolder = TemporaryFolder()

    @Test
    fun packagedGlobalModelAndSimulationCorpusMatchGoldenHashes() {
        val assets = findPackagedAssets()
        val perVideoDirectory = File(assets, "switch_models")
        val perVideoModels = perVideoDirectory.listFiles()
            ?.filter { it.isFile && it.name.matches(Regex("video_[0-9]+\\.txt")) }
            ?.sortedBy(File::getName)
            .orEmpty()
        assertEquals(100, perVideoModels.size)

        val corpusDigest = MessageDigest.getInstance("SHA-256")
        perVideoModels.forEach { model ->
            corpusDigest.update("switch_models/${model.name}".toByteArray(Charsets.UTF_8))
            model.inputStream().use { input -> updateDigest(corpusDigest, input) }
        }
        assertEquals(
            "653a850ebc11ddb38ede4e5da06799a78abc80c05e33d7271dea509665c70b05",
            corpusDigest.hex(),
        )

        val globalModel = File(assets, "switch_models_global/video_global.txt")
        val globalDigest = MessageDigest.getInstance("SHA-256")
        globalModel.inputStream().use { input -> updateDigest(globalDigest, input) }
        assertEquals(
            "bd032282f7067e5b607bb32215542f7e9add800e2a5cee66237c3c784f20fae7",
            globalDigest.hex(),
        )

        val installerDigest = MessageDigest.getInstance("SHA-256")
        val gamoraPolicy = File(assets, "gamora/policy_v1.xgp")
        val gamoraDigest = MessageDigest.getInstance("SHA-256")
        gamoraPolicy.inputStream().use { input -> updateDigest(gamoraDigest, input) }
        assertEquals(
            XPlayerAssetInstaller.EXPECTED_GAMORA_POLICY_DIGEST,
            gamoraDigest.hex(),
        )
        assertEquals(478_652L, gamoraPolicy.length())

        installerDigest.update("prebuilt-global-gamora-v1".toByteArray(Charsets.UTF_8))
        perVideoModels.forEach { model ->
            installerDigest.update("switch_models/${model.name}".toByteArray(Charsets.UTF_8))
            model.inputStream().use { input -> updateDigest(installerDigest, input) }
        }
        installerDigest.update(
            "switch_models_global/video_global.txt".toByteArray(Charsets.UTF_8),
        )
        globalModel.inputStream().use { input -> updateDigest(installerDigest, input) }
        installerDigest.update("gamora/policy_v1.xgp".toByteArray(Charsets.UTF_8))
        gamoraPolicy.inputStream().use { input -> updateDigest(installerDigest, input) }
        assertEquals(XPlayerAssetInstaller.EXPECTED_ASSET_DIGEST, installerDigest.hex())

        var lineCount = 0
        var firstLine: String? = null
        var secondLine: String? = null
        var lastLine: String? = null
        globalModel.forEachLine { line ->
            lineCount++
            if (lineCount == 1) firstLine = line
            if (lineCount == 2) secondLine = line
            lastLine = line
        }
        assertEquals(29_754, lineCount)
        assertEquals("29.754", firstLine)
        assertEquals("0.001 1264", secondLine)
        assertEquals("29.753 2", lastLine)
    }

    @Test
    fun interactiveSelectsGlobalDirectoryButSimulationKeepsPerVideoModels() {
        val root = temporaryFolder.newFolder("models")
        File(root, "video_1.txt").writeText("2\n1 1\n")
        val global = File(root, "global").apply { mkdirs() }
        File(global, "video_global.txt").writeText("3\n1 1\n")

        assertSame(
            root,
            XPlayerAssetInstaller.directoryForMode(
                root,
                PlaybackMode.SEEDED_SIMULATION,
            ),
        )
        assertEquals(
            global,
            XPlayerAssetInstaller.directoryForMode(
                root,
                PlaybackMode.INTERACTIVE_PLAYER,
            ),
        )
    }

    private fun findPackagedAssets(): File =
        listOf(
            File("src/main/assets"),
            File("app/src/main/assets"),
        ).firstOrNull { File(it, "switch_models").isDirectory }
            ?: error("Unable to find packaged XPlayer assets from ${File(".").absolutePath}")

    private fun updateDigest(digest: MessageDigest, input: java.io.InputStream) {
        val buffer = ByteArray(DEFAULT_BUFFER_SIZE)
        while (true) {
            val count = input.read(buffer)
            if (count < 0) return
            digest.update(buffer, 0, count)
        }
    }

    private fun MessageDigest.hex(): String =
        digest().joinToString("") { "%02x".format(it) }
}
