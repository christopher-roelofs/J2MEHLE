package org.j2me.launcher

import androidx.compose.ui.window.ComposeUIViewController
import platform.UIKit.UIViewController

/**
 * iOS entrypoint, called from Swift via `LauncherViewControllerKt.LauncherViewController()`.
 * The Xcode project hosts this in a `UIHostingController` or as the root view controller.
 *
 * Platform IO is stubbed for now — wiring the iOS file picker (UIDocumentPicker)
 * and bundling the C++ runtime as a static library are follow-on tasks.
 */
fun LauncherViewController(): UIViewController = ComposeUIViewController {
    LauncherApp()
}

actual suspend fun pickDirectory(): String? = null
actual fun loadLastLibrary(): String? = null
actual fun saveLastLibrary(path: String) {}
actual suspend fun scanDir(path: String): List<LibraryItem> = emptyList()
actual fun parentDir(path: String): String? = null
actual fun leafName(path: String): String = path.substringAfterLast('/')
actual fun samePath(a: String, b: String): Boolean = a == b
// No native runtime on iOS yet, so no layouts to enumerate. Empty list
// makes the dropdown appear empty rather than promising names that don't
// exist on this build.
actual fun discoverKeypadLayouts(): List<String> = emptyList()
actual fun gameStem(entry: GameEntry): String = jarStem(entry.jarPath)
actual fun hasFileAccess(): Boolean = true
actual fun requestFileAccess() {}
@androidx.compose.runtime.Composable actual fun PickerHost() {}

actual fun loadGameConfig(stem: String): GameConfig = GameConfig()
actual fun saveGameConfig(stem: String, config: GameConfig): Boolean = false
actual suspend fun launchGame(entry: GameEntry, hideLauncher: (Boolean) -> Unit) {
    throw UnsupportedOperationException("iOS runtime not yet wired")
}
