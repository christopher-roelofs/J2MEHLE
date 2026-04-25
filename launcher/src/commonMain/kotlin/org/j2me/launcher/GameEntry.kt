package org.j2me.launcher

import androidx.compose.ui.graphics.ImageBitmap

/**
 * A single entry in the game library — one JAR plus the metadata we pulled
 * from its MIDP MANIFEST.MF. Icon is optional (not every MIDlet ships one,
 * and not every icon path resolves inside the JAR).
 *
 * [jarPath] is an opaque platform path string. On JVM/Android it's a
 * filesystem path; on iOS/web it's whatever the platform layer chose to use
 * as a stable identifier for that JAR.
 */
data class GameEntry(
    val jarPath: String,
    val title: String,
    val vendor: String?,
    val version: String?,
    val midletClass: String,
    val iconPath: String?,
    val icon: ImageBitmap?,
) {
    val displayTitle: String
        get() = title.ifBlank {
            jarPath.substringAfterLast('/').substringAfterLast('\\').substringBeforeLast('.')
        }
}

/**
 * A single row in the navigable library view — either a subdirectory or a
 * playable game. The launcher UI treats these uniformly: folders are
 * clickable (descend), games are clickable (launch).
 */
sealed class LibraryItem {
    data class Folder(val path: String, val displayName: String) : LibraryItem()
    data class Game(val entry: GameEntry) : LibraryItem()
}
