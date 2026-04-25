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
actual fun discoverKeypadLayouts(): List<String> = listOf("minimal", "numpad")
actual fun loadGameConfig(stem: String): GameConfig {
    val raw = localStorage.getItem("j2me.cfg.$stem") ?: return GameConfig()
    val cfg = GameConfig()
    Regex(""""resolution"\s*:\s*"([^"]*)"""").find(raw)?.let { cfg.resolution = it.groupValues[1] }
    Regex(""""keypad_layout"\s*:\s*"([^"]*)"""").find(raw)?.let { cfg.keypadLayout = it.groupValues[1] }
    Regex(""""keypad_visible"\s*:\s*(true|false)""").find(raw)?.let {
        cfg.keypadVisible = it.groupValues[1] == "true"
    }
    return cfg
}
actual fun saveGameConfig(stem: String, config: GameConfig): Boolean {
    val json = """{"resolution":"${config.resolution}","keypad_layout":"${config.keypadLayout}","keypad_visible":${config.keypadVisible}}"""
    localStorage.setItem("j2me.cfg.$stem", json)
    return true
}
actual suspend fun launchGame(entry: GameEntry, hideLauncher: (Boolean) -> Unit) {
    throw UnsupportedOperationException("web runtime not yet wired")
}
