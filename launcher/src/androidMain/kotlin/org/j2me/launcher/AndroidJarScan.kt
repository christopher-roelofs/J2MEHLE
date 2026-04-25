package org.j2me.launcher

import android.graphics.BitmapFactory
import android.net.Uri
import androidx.compose.ui.graphics.ImageBitmap
import androidx.compose.ui.graphics.asImageBitmap
import androidx.documentfile.provider.DocumentFile
import java.io.InputStream
import java.util.jar.Manifest
import java.util.zip.ZipInputStream

/**
 * Android-side library scanner. Operates on SAF tree URIs rather than
 * filesystem paths because games may live under a user-picked folder that
 * the app has no direct fs access to (only ContentResolver).
 *
 * JARs are streamed via ContentResolver.openInputStream and parsed with
 * ZipInputStream — we can't use java.util.zip.ZipFile because it requires
 * a seekable filesystem File.
 */

internal fun decodeBitmapAndroid(bytes: ByteArray): ImageBitmap? {
    return try {
        BitmapFactory.decodeByteArray(bytes, 0, bytes.size)?.asImageBitmap()
    } catch (_: Exception) {
        null
    }
}

internal fun scanDirAndroid(treeUri: String): List<LibraryItem> {
    val activity = ActivityHolder.current ?: return emptyList()
    val dir = DocumentFile.fromTreeUri(activity, Uri.parse(treeUri)) ?: return emptyList()
    if (!dir.isDirectory) return emptyList()

    val children = dir.listFiles()
    val folders = children
        .filter { it.isDirectory }
        .sortedBy { (it.name ?: "").lowercase() }
        .map { LibraryItem.Folder(it.uri.toString(), it.name ?: "?") }

    val games = children
        .filter { it.isFile && (it.name ?: "").endsWith(".jar", ignoreCase = true) }
        .mapNotNull { parseJarFromUri(it) }
        .sortedBy { it.displayTitle.lowercase() }
        .map(LibraryItem::Game)

    return folders + games
}

private fun parseJarFromUri(doc: DocumentFile): GameEntry? {
    val activity = ActivityHolder.current ?: return null
    return try {
        // First pass: pull manifest. We need a fresh stream because
        // ZipInputStream is forward-only.
        val (manifestText, iconPathRaw) = activity.contentResolver.openInputStream(doc.uri)
            ?.use { readManifest(it) } ?: return null

        val midlet1 = parseManifestAttr(manifestText, "MIDlet-1") ?: return null
        val parts = midlet1.split(",", limit = 3).map { it.trim() }
        if (parts.size < 3) return null
        val (title, _, midletClass) = parts

        val iconPath = iconPathRaw?.takeIf { it.isNotBlank() }?.trimStart('/')
        val iconBytes = iconPath?.let { p ->
            activity.contentResolver.openInputStream(doc.uri)?.use { extractEntry(it, p) }
        }

        GameEntry(
            jarPath = doc.uri.toString(),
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
                manifest.mainAttributes.forEach { (k, v) -> sb.append(k).append(": ").append(v).append("\n") }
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
