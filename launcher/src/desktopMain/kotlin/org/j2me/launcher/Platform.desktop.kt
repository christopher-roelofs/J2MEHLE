package org.j2me.launcher

import androidx.compose.ui.graphics.ImageBitmap
import androidx.compose.ui.graphics.toComposeImageBitmap
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.withContext
import org.jetbrains.skia.Image
import java.io.File
import javax.swing.JFileChooser
import javax.swing.UIManager

private fun decodeBitmap(bytes: ByteArray): ImageBitmap? = try {
    Image.makeFromEncoded(bytes).toComposeImageBitmap()
} catch (_: Exception) {
    null
}

/**
 * Directory picker. Swing's JFileChooser with DIRECTORIES_ONLY is the only
 * cross-platform option that reliably picks a folder *containing subfolders*
 * — AWT's FileDialog in directory mode silently refuses those on Linux.
 */
actual suspend fun pickDirectory(): String? = withContext(Dispatchers.Default) {
    runCatching {
        UIManager.setLookAndFeel(UIManager.getSystemLookAndFeelClassName())
    }
    val chooser = JFileChooser().apply {
        dialogTitle = "Pick games folder"
        fileSelectionMode = JFileChooser.DIRECTORIES_ONLY
        val start = loadLastLibraryJvm()?.let { File(it).parentFile }
            ?: File(System.getProperty("user.home"))
        currentDirectory = start
    }
    val result = chooser.showOpenDialog(null)
    if (result == JFileChooser.APPROVE_OPTION) chooser.selectedFile.absolutePath else null
}

actual fun loadLastLibrary(): String? = loadLastLibraryJvm()
actual fun saveLastLibrary(path: String) = saveLastLibraryJvm(path)

actual suspend fun scanDir(path: String): List<LibraryItem> = withContext(Dispatchers.IO) {
    scanDirJvm(File(path), ::decodeBitmap)
}

actual fun parentDir(path: String): String? = File(path).parentFile?.absolutePath

actual fun leafName(path: String): String = File(path).name

actual fun samePath(a: String, b: String): Boolean = try {
    File(a).canonicalFile == File(b).canonicalFile
} catch (_: Exception) {
    a == b
}

actual fun discoverKeypadLayouts(): List<String> {
    val runtime = LaunchRuntime.findRuntime() ?: return defaultLayouts()
    val candidates = listOf(
        runtime.parentFile?.parentFile?.resolve("assets/keypad/layouts"),
        runtime.parentFile?.resolve("assets/keypad/layouts"),
        File("runtime/assets/keypad/layouts"),
    )
    val dir = candidates.firstOrNull { it != null && it.isDirectory } ?: return defaultLayouts()
    val found = dir.listFiles { f -> f.isDirectory && File(f, "layout.json").isFile }
        ?.map { it.name }
        ?.sorted()
        .orEmpty()
    return if (found.isEmpty()) defaultLayouts() else found
}

private fun defaultLayouts() = listOf("minimal", "numpad")

actual fun loadGameConfig(stem: String): GameConfig = loadGameConfigJvm(stem)
actual fun saveGameConfig(stem: String, config: GameConfig): Boolean =
    saveGameConfigJvm(stem, config)

actual suspend fun launchGame(entry: GameEntry, hideLauncher: (Boolean) -> Unit) {
    val process = LaunchRuntime.launch(entry)
    hideLauncher(false)
    try {
        withContext(Dispatchers.IO) { process.waitFor() }
    } finally {
        hideLauncher(true)
    }
}
