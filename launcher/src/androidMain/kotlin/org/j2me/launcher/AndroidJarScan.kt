package org.j2me.launcher

import android.graphics.BitmapFactory
import androidx.compose.ui.graphics.ImageBitmap
import androidx.compose.ui.graphics.asImageBitmap
import java.io.File
import java.io.FileInputStream
import java.io.InputStream
import java.util.jar.Manifest
import java.util.zip.ZipInputStream

/**
 * Library scanner. With MANAGE_EXTERNAL_STORAGE granted we read the
 * filesystem directly via java.io.File — no SAF DocumentsProvider, no
 * stale cache, deletions show up immediately. The launcher path strings
 * stored in shared prefs and passed through the launcher UI are
 * absolute filesystem paths everywhere now.
 */

internal fun decodeBitmapAndroid(bytes: ByteArray): ImageBitmap? {
    return try {
        BitmapFactory.decodeByteArray(bytes, 0, bytes.size)?.asImageBitmap()
    } catch (_: Exception) {
        null
    }
}

internal fun scanDirAndroid(path: String): List<LibraryItem> {
    val dir = File(path)
    if (!dir.isDirectory) return emptyList()

    val rawFiles = dir.listFiles()?.toList().orEmpty()
    // Android's MediaStore "trash" renames files to .trashed-<ts>-<name>
    // and keeps them on disk for ~30 days. The Files app hides those;
    // we should too. Same for any dotfile / hidden file.
    val files = rawFiles.filter { !it.name.startsWith(".") }

    val folders = files
        .filter { it.isDirectory }
        .sortedBy { it.name.lowercase() }
        .map { LibraryItem.Folder(it.absolutePath, it.name) }

    val games = files
        .filter { it.isFile && it.name.endsWith(".jar", ignoreCase = true) }
        .mapNotNull { parseJarFromFile(it) }
        .sortedBy { it.displayTitle.lowercase() }
        .map(LibraryItem::Game)

    return folders + games
}

private fun parseJarFromFile(file: File): GameEntry? {
    return try {
        val (manifestText, iconPathRaw) =
            FileInputStream(file).use { readManifest(it) } ?: return null
        val midlet1 = parseManifestAttr(manifestText, "MIDlet-1") ?: return null
        val parts = midlet1.split(",", limit = 3).map { it.trim() }
        if (parts.size < 3) return null
        val (title, _, midletClass) = parts
        val iconPath = iconPathRaw?.takeIf { it.isNotBlank() }?.trimStart('/')
        val iconBytes = iconPath?.let { p ->
            FileInputStream(file).use { extractEntry(it, p) }
        }
        GameEntry(
            jarPath = file.absolutePath,
            title = title,
            vendor = parseManifestAttr(manifestText, "MIDlet-Vendor"),
            version = parseManifestAttr(manifestText, "MIDlet-Version"),
            midletClass = midletClass,
            iconPath = iconPath,
            icon = iconBytes?.let(::decodeBitmapAndroid),
        )
    } catch (_: Exception) {
        null
    }
}

private fun readManifest(input: InputStream): Pair<String, String?>? {
    ZipInputStream(input).use { zis ->
        var entry = zis.nextEntry
        while (entry != null) {
            if (entry.name.equals("META-INF/MANIFEST.MF", ignoreCase = true)) {
                val bytes = zis.readBytes()
                val manifest = Manifest(bytes.inputStream())
                val sb = StringBuilder()
                manifest.mainAttributes.forEach { (k, v) ->
                    sb.append(k).append(": ").append(v).append("\n")
                }
                val midlet1 = manifest.mainAttributes.getValue("MIDlet-1")
                val iconPath = midlet1?.split(",", limit = 3)?.getOrNull(1)?.trim()
                return sb.toString() to iconPath
            }
            entry = zis.nextEntry
        }
    }
    return null
}

private fun parseManifestAttr(manifestText: String, key: String): String? {
    val regex = Regex("^${Regex.escape(key)}:\\s*(.+)$", RegexOption.MULTILINE)
    return regex.find(manifestText)?.groupValues?.get(1)?.trim()
}

private fun extractEntry(input: InputStream, path: String): ByteArray? {
    val targets = listOfNotNull(path, path.substringAfterLast('/').takeIf { it != path })
    ZipInputStream(input).use { zis ->
        var entry = zis.nextEntry
        while (entry != null) {
            if (entry.name in targets) return zis.readBytes()
            entry = zis.nextEntry
        }
    }
    return null
}
