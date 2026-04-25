package org.j2me.launcher

import android.content.SharedPreferences
import android.net.Uri
import android.preference.PreferenceManager
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.withContext

private const val PREF_LAST_LIBRARY = "last_library_uri"

private fun prefs(): SharedPreferences? {
    val activity = ActivityHolder.current ?: return null
    @Suppress("DEPRECATION")
    return PreferenceManager.getDefaultSharedPreferences(activity)
}

actual suspend fun pickDirectory(): String? {
    val activity = ActivityHolder.current ?: return null
    return activity.pickDirectoryInternal()
}

actual fun loadLastLibrary(): String? = prefs()?.getString(PREF_LAST_LIBRARY, null)

actual fun saveLastLibrary(path: String) {
    prefs()?.edit()?.putString(PREF_LAST_LIBRARY, path)?.apply()
}

actual suspend fun scanDir(path: String): List<LibraryItem> = withContext(Dispatchers.IO) {
    scanDirAndroid(path)
}

actual fun parentDir(path: String): String? {
    // SAF tree URIs encode the document tree path; navigating "up" inside a
    // tree means walking the DocumentFile.parentFile chain. The picked root
    // has no parent — return null there so the back button hides.
    val activity = ActivityHolder.current ?: return null
    val doc = androidx.documentfile.provider.DocumentFile.fromTreeUri(activity, Uri.parse(path))
        ?: return null
    return doc.parentFile?.uri?.toString()
}

actual fun leafName(path: String): String {
    val activity = ActivityHolder.current ?: return path.substringAfterLast('/')
    val doc = androidx.documentfile.provider.DocumentFile.fromTreeUri(activity, Uri.parse(path))
    return doc?.name ?: path.substringAfterLast('/')
}

actual fun samePath(a: String, b: String): Boolean = a == b

actual fun discoverKeypadLayouts(): List<String> {
    // Layouts ship inside the SDL runtime APK at assets/keypad/layouts/.
    // The launcher app doesn't have direct access to that AssetManager;
    // for now offer the same defaults the runtime ships with.
    return listOf("minimal", "numpad")
}

actual fun loadGameConfig(stem: String): GameConfig = loadGameConfigJvm(stem)
actual fun saveGameConfig(stem: String, config: GameConfig): Boolean =
    saveGameConfigJvm(stem, config)

actual suspend fun launchGame(entry: GameEntry, hideLauncher: (Boolean) -> Unit) {
    // TODO: hand off to com.j2me.runtime.J2meActivity via Intent once the
    // runtime app is taught to read JAR + MIDlet-class extras instead of its
    // hardcoded assets/game.jar. For now, surface the gap to the UI.
    throw UnsupportedOperationException(
        "Android runtime handoff is not wired yet — install runtime/android separately to play.",
    )
}
