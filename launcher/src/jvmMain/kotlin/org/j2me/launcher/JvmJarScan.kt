package org.j2me.launcher

import androidx.compose.ui.graphics.ImageBitmap
import java.io.File
import java.util.jar.Manifest
import java.util.zip.ZipFile

/**
 * Shared JVM scanner used by both the Desktop and Android targets. Reads a
 * JAR's MIDP manifest and pulls the icon out of the archive when present.
 *
 * Image decoding is platform-specific (skia on desktop, BitmapFactory on
 * Android), so the caller passes in [decodeBitmap] — a per-target decoder
 * that turns raw image bytes into an [ImageBitmap].
 *
 * MIDP-2.0 MANIFEST.MF format for the game pointer:
 *     MIDlet-1: <display name>, <icon path>, <main class>
 */
internal fun parseJarEntry(jar: File, decodeBitmap: (ByteArray) -> ImageBitmap?): GameEntry? {
    return try {
        ZipFile(jar).use { zip ->
            val manifestEntry = zip.getEntry("META-INF/MANIFEST.MF") ?: return null
            val manifest = zip.getInputStream(manifestEntry).use { Manifest(it) }
            val attrs = manifest.mainAttributes

            val midlet1 = attrs.getValue("MIDlet-1") ?: return null
            val parts = midlet1.split(",", limit = 3).map { it.trim() }
            if (parts.size < 3) return null
            val (title, iconPathRaw, midletClass) = parts

            val iconPath = iconPathRaw.takeIf { it.isNotBlank() }?.trimStart('/')
            val icon = iconPath?.let { loadIconBytes(zip, it) }?.let(decodeBitmap)

            GameEntry(
                jarPath = jar.absolutePath,
                title = title,
                vendor = attrs.getValue("MIDlet-Vendor"),
                version = attrs.getValue("MIDlet-Version"),
                midletClass = midletClass,
                iconPath = iconPath,
                icon = icon,
            )
        }
    } catch (_: Exception) {
        null
    }
}

private fun loadIconBytes(zip: ZipFile, path: String): ByteArray? {
    val candidates = listOfNotNull(
        path,
        path.substringAfterLast('/').takeIf { it != path },
    )
    for (p in candidates) {
        val entry = zip.getEntry(p) ?: continue
        return runCatching {
            zip.getInputStream(entry).use { it.readBytes() }
        }.getOrNull() ?: continue
    }
    return null
}

internal fun scanDirJvm(dir: File, decodeBitmap: (ByteArray) -> ImageBitmap?): List<LibraryItem> {
    if (!dir.isDirectory) return emptyList()
    val children = dir.listFiles().orEmpty()
    val folders = children
        .filter { it.isDirectory }
        .sortedBy { it.name.lowercase() }
        .map { LibraryItem.Folder(it.absolutePath, it.name) }
    val games = children
        .filter { it.isFile && it.extension.equals("jar", ignoreCase = true) }
        .mapNotNull { parseJarEntry(it, decodeBitmap) }
        .sortedBy { it.displayTitle.lowercase() }
        .map(LibraryItem::Game)
    return folders + games
}
