package org.j2me.launcher

import android.content.Intent
import android.content.SharedPreferences
import android.net.Uri
import android.preference.PreferenceManager
import kotlinx.coroutines.CompletableDeferred
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.withContext
import java.io.File

private const val PREF_LAST_LIBRARY = "last_library_uri"

/** Intent extras the runtime's J2meActivity reads to override args.cfg. */
const val EXTRA_JAR_PATH = "com.j2me.runtime.JAR_PATH"
const val EXTRA_MIDLET_CLASS = "com.j2me.runtime.MIDLET_CLASS"
const val EXTRA_RESOLUTION = "com.j2me.runtime.RESOLUTION"
const val EXTRA_GAME_STEM = "com.j2me.runtime.GAME_STEM"

private fun prefs(): SharedPreferences? {
    val activity = ActivityHolder.current ?: return null
    @Suppress("DEPRECATION")
    return PreferenceManager.getDefaultSharedPreferences(activity)
}

actual suspend fun pickDirectory(): String? {
    val activity = ActivityHolder.current ?: return null
    val deferred = CompletableDeferred<String?>()
    val start = loadLastLibrary()?.takeIf { it.startsWith("/") && File(it).isDirectory }
        ?: android.os.Environment.getExternalStorageDirectory().absolutePath
    activity.pickerRequest.value = PickerRequest(start) { picked ->
        deferred.complete(picked)
        activity.pickerRequest.value = null
    }
    return deferred.await()
}

actual fun loadLastLibrary(): String? {
    val saved = prefs()?.getString(PREF_LAST_LIBRARY, null) ?: return null
    // Legacy SAF tree URIs (content://...) survive in shared prefs from
    // previous installs. Now that the picker returns a filesystem path,
    // ignore anything that isn't an absolute path so the user gets the
    // empty-state prompt and re-picks via the new picker.
    return saved.takeIf { it.startsWith("/") }
}

actual fun saveLastLibrary(path: String) {
    prefs()?.edit()?.putString(PREF_LAST_LIBRARY, path)?.apply()
}

actual suspend fun scanDir(path: String): List<LibraryItem> = withContext(Dispatchers.IO) {
    scanDirAndroid(path)
}

actual fun parentDir(path: String): String? = File(path).parentFile?.absolutePath

actual fun leafName(path: String): String = File(path).name.ifEmpty { path }

actual fun samePath(a: String, b: String): Boolean = try {
    File(a).canonicalFile == File(b).canonicalFile
} catch (_: Exception) {
    a == b
}

actual fun hasFileAccess(): Boolean {
    // MANAGE_EXTERNAL_STORAGE became the gate for scanning arbitrary
    // /storage/emulated/0/<dir>/ paths starting in Android 11 (R, API 30).
    // Older versions can use READ_EXTERNAL_STORAGE for the same coverage,
    // and minSdk is 24 so we'd need that fallback for anyone on a 7.0–10
    // device — for now the launcher just gates on isExternalStorageManager.
    return if (android.os.Build.VERSION.SDK_INT >= android.os.Build.VERSION_CODES.R) {
        android.os.Environment.isExternalStorageManager()
    } else {
        true  // pre-R: legacy storage rules; File access works without grant
    }
}

@androidx.compose.runtime.Composable
actual fun PickerHost() {
    val activity = ActivityHolder.current ?: return
    val request = activity.pickerRequest.value
    if (request != null) FolderPickerDialog(request)
}

actual fun requestFileAccess() {
    val activity = ActivityHolder.current ?: return
    if (android.os.Build.VERSION.SDK_INT < android.os.Build.VERSION_CODES.R) return
    val intent = android.content.Intent(
        android.provider.Settings.ACTION_MANAGE_APP_ALL_FILES_ACCESS_PERMISSION,
        Uri.parse("package:${activity.packageName}"),
    )
    runCatching { activity.startActivity(intent) }
}

actual fun discoverKeypadLayouts(): List<String> {
    // Read the runtime APK's assets/keypad/layouts/ via AssetManager — the
    // launcher AAR is packaged alongside the runtime in the same APK, so
    // its AssetManager sees the merged asset tree. Each subfolder must
    // contain a layout.json; we return the human-readable name from that
    // JSON (matches the runtime's set_layout_by_name() lookup, and is what
    // the user actually wants to see in the config dropdown).
    //
    // Order mirrors the runtime's scan_layouts() (overlay.cpp): the three
    // built-ins lead in a fixed sequence, anything else alphabetical.
    val activity = ActivityHolder.current ?: return emptyList()
    val folders = runCatching {
        activity.assets.list("keypad/layouts")?.toList().orEmpty()
    }.getOrDefault(emptyList())
    return folders
        .mapNotNull { folder ->
            readLayoutName(activity, folder)?.let { folder to it }
        }
        .sortedWith(builtinFirst { it.first })
        .map { it.second }
}

private fun readLayoutName(activity: LauncherActivity, folder: String): String? = runCatching {
    activity.assets.open("keypad/layouts/$folder/layout.json").use { input ->
        val text = input.bufferedReader().readText()
        Regex(""""name"\s*:\s*"([^"]*)"""")
            .find(text)?.groupValues?.get(1)?.takeIf { it.isNotBlank() }
    }
}.getOrNull()

actual fun loadGameConfig(stem: String): GameConfig = loadGameConfigJvm(stem)
actual fun saveGameConfig(stem: String, config: GameConfig): Boolean =
    saveGameConfigJvm(stem, config)

actual suspend fun launchGame(entry: GameEntry, hideLauncher: (Boolean) -> Unit) {
    val activity = ActivityHolder.current
        ?: throw IllegalStateException("LauncherActivity not registered")

    val stem = gameStem(entry)

    // Two paths into the runtime:
    //  - jarPath is already a filesystem path (MANAGE_EXTERNAL_STORAGE
    //    granted, scanner returned File.absolutePath). The :runtime
    //    process inherits the same permission and can fopen() it
    //    directly, so we skip the copy entirely.
    //  - jarPath is a SAF content:// URI (no MANAGE access yet, or the
    //    library is on non-primary storage). Copy into filesDir/games/
    //    so the runtime's std::ifstream can read it.
    val jarPathForRuntime: String = if (entry.jarPath.startsWith("/")) {
        entry.jarPath
    } else {
        val gamesDir = File(activity.filesDir, "games").apply { mkdirs() }
        val cachedJar = File(gamesDir, "$stem.jar")
        withContext(Dispatchers.IO) {
            val source = Uri.parse(entry.jarPath)
            activity.contentResolver.openInputStream(source)?.use { input ->
                cachedJar.outputStream().use { output -> input.copyTo(output) }
            } ?: throw IllegalStateException("could not open $source for read")
        }
        cachedJar.absolutePath
    }

    val cfg = loadGameConfig(stem)
    val resolution = cfg.resolution.takeIf { it.isNotBlank() } ?: "auto"

    val runtimeIntent = Intent().apply {
        setClassName(activity, "com.j2me.runtime.J2meActivity")
        putExtra(EXTRA_JAR_PATH, jarPathForRuntime)
        putExtra(EXTRA_MIDLET_CLASS, entry.midletClass)
        putExtra(EXTRA_RESOLUTION, resolution)
        putExtra(EXTRA_GAME_STEM, stem)
        addFlags(Intent.FLAG_ACTIVITY_NEW_TASK)
    }

    hideLauncher(true)
    activity.startActivity(runtimeIntent)
}

/** Stable per-game identifier — the JAR filename (sans extension),
 *  sanitised. Drives both the cached JAR filename and the saves/config
 *  path so the launcher's config dialog and the runtime read/write the
 *  same place. */
actual fun gameStem(entry: GameEntry): String =
    File(entry.jarPath).nameWithoutExtension
        .ifBlank { "game" }
        .replace(Regex("[^A-Za-z0-9._-]"), "_")
