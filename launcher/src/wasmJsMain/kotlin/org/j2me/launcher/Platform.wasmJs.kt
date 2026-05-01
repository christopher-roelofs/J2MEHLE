package org.j2me.launcher

import androidx.compose.ui.ExperimentalComposeUiApi
import androidx.compose.ui.window.CanvasBasedWindow
import kotlinx.browser.localStorage

/**
 * Web entrypoint. Renders the launcher into a full-window canvas. Platform IO
 * uses localStorage for the last-library pointer; actual game launching falls
 * through to the `runtime/web/` build (separate workstream).
 */
@OptIn(ExperimentalComposeUiApi::class)
fun main() {
    CanvasBasedWindow(canvasElementId = "ComposeTarget", title = "j2me launcher") {
        LauncherApp()
    }
}

private const val LAST_LIB_KEY = "j2me.last_library"

actual suspend fun pickDirectory(): String? = null
actual fun loadLastLibrary(): String? = localStorage.getItem(LAST_LIB_KEY)
actual fun saveLastLibrary(path: String) {
    localStorage.setItem(LAST_LIB_KEY, path)
}
actual suspend fun scanDir(path: String): List<LibraryItem> = emptyList()
actual fun parentDir(path: String): String? = null
actual fun leafName(path: String): String = path.substringAfterLast('/')
actual fun samePath(a: String, b: String): Boolean = a == b
// No native runtime on the web yet, so no layouts to enumerate.
actual fun discoverKeypadLayouts(): List<String> = emptyList()
actual fun gameStem(entry: GameEntry): String = jarStem(entry.jarPath)
actual fun hasFileAccess(): Boolean = true
actual fun requestFileAccess() {}
@androidx.compose.runtime.Composable actual fun PickerHost() {}

actual fun loadGameConfig(stem: String): GameConfig {
    val raw = localStorage.getItem("j2me.cfg.$stem") ?: return GameConfig()
    val cfg = GameConfig()
    Regex(""""resolution"\s*:\s*"([^"]*)"""").find(raw)?.let { cfg.resolution = it.groupValues[1] }
    Regex(""""keypad_layout"\s*:\s*"([^"]*)"""").find(raw)?.let { cfg.keypadLayout = it.groupValues[1] }
    Regex(""""keypad_visible"\s*:\s*(true|false)""").find(raw)?.let {
        cfg.keypadVisible = it.groupValues[1] == "true"
    }
    Regex(""""transparent_color_key"\s*:\s*"([^"]*)"""").find(raw)?.let {
        cfg.transparentColorKey = it.groupValues[1]
    }
    Regex(""""phone_type"\s*:\s*"([^"]*)"""").find(raw)?.let {
        cfg.phoneType = it.groupValues[1].ifBlank { "default" }
    }
    Regex(""""softkey_swap"\s*:\s*(true|false)""").find(raw)?.let {
        cfg.softkeySwap = it.groupValues[1] == "true"
    }
    return cfg
}
actual fun saveGameConfig(stem: String, config: GameConfig): Boolean {
    val json = """{"resolution":"${config.resolution}","keypad_layout":"${config.keypadLayout}","keypad_visible":${config.keypadVisible},"transparent_color_key":"${config.transparentColorKey}","phone_type":"${config.phoneType}","softkey_swap":${config.softkeySwap}}"""
    localStorage.setItem("j2me.cfg.$stem", json)
    return true
}
actual suspend fun launchGame(entry: GameEntry, hideLauncher: (Boolean) -> Unit) {
    throw UnsupportedOperationException("web runtime not yet wired")
}
