package com.example.xquicdemo

import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertTrue
import org.junit.Test
import org.w3c.dom.Element
import java.io.File
import javax.xml.parsers.DocumentBuilderFactory

class LauncherManifestContractTest {

    @Test
    fun videoActivityIsTheOnlyExportedLauncherAndLegacyActivitiesRemainInternal() {
        val manifest = File("src/main/AndroidManifest.xml")
        assertTrue("app manifest must exist from the module test working directory", manifest.isFile)

        val factory = DocumentBuilderFactory.newInstance().apply { isNamespaceAware = true }
        val document = factory.newDocumentBuilder().parse(manifest)
        val activityNodes = document.getElementsByTagName("activity")
        val activities = (0 until activityNodes.length)
            .map { activityNodes.item(it) as Element }

        val launchers = activities.filter(::hasMainLauncherFilter)
        assertEquals(1, launchers.size)
        assertEquals(".VideoActivity", androidAttribute(launchers.single(), "name"))
        assertEquals("true", androidAttribute(launchers.single(), "exported"))
        assertEquals(
            "VideoActivity must follow the user's system auto-rotate lock",
            "fullUser",
            androidAttribute(launchers.single(), "screenOrientation"),
        )

        listOf(".MainActivity", ".ShortConnActivity", ".LongConnActivity", ".SetActivity")
            .forEach { legacyName ->
                val legacy = activities.singleOrNull {
                    androidAttribute(it, "name") == legacyName
                }
                assertNotNull("legacy source activity must remain declared: $legacyName", legacy)
                assertFalse("legacy activity must not be a launcher: $legacyName", hasMainLauncherFilter(legacy!!))
            }

        val mainActivity = activities.single { androidAttribute(it, "name") == ".MainActivity" }
        assertEquals("false", androidAttribute(mainActivity, "exported"))
    }

    private fun hasMainLauncherFilter(activity: Element): Boolean {
        val filters = activity.getElementsByTagName("intent-filter")
        return (0 until filters.length).any { filterIndex ->
            val filter = filters.item(filterIndex) as Element
            val actions = filter.getElementsByTagName("action")
            val categories = filter.getElementsByTagName("category")
            val hasMain = (0 until actions.length).any { index ->
                androidAttribute(actions.item(index) as Element, "name") == "android.intent.action.MAIN"
            }
            val hasLauncher = (0 until categories.length).any { index ->
                androidAttribute(categories.item(index) as Element, "name") ==
                    "android.intent.category.LAUNCHER"
            }
            hasMain && hasLauncher
        }
    }

    private fun androidAttribute(element: Element, name: String): String =
        element.getAttributeNS(ANDROID_NAMESPACE, name)

    private companion object {
        const val ANDROID_NAMESPACE = "http://schemas.android.com/apk/res/android"
    }
}
