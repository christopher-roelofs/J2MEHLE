package org.j2me.launcher

/**
 * Platform-specific surface used by the shared launcher UI.
 *
 * Every operation that touches the filesystem, the OS UI (file pickers,
 * dialogs), or the native j2me runtime binary lives here. Pure data
 * manipulation and Compose UI stay in commonMain.
 */

/** Pick a directory using the platform's native picker. Suspends because
 *  on Android the SAF picker is async; desktop blocks on Swing. */
expect suspend fun pickDirectory(): String?

/** Recall the last library directory the user picked, or null on first run. */
expect fun loadLastLibrary(): String?

/** Persist the user's library choice. Best-effort; failures are swallowed. */
expect fun saveLastLibrary(path: String)

/** Return the immediate children of [path] as folders + parsed game entries. */
expect suspend fun scanDir(path: String): List<LibraryItem>

/** Return the parent directory path of [path], or null if [path] is a root. */
expect fun parentDir(path: String): String?

/** Return the leaf name of [path] (the last path component). */
expect fun leafName(path: String): String

/** Are these two paths the same directory after canonicalisation? */
expect fun samePath(a: String, b: String): Boolean

/** List the keypad layouts shipped alongside the runtime, with a minimal default fallback. */
expect fun discoverKeypadLayouts(): List<String>

/**
 * Comparator that pins the two built-in layout folders (default, numpad)
 * to the front of the list in that fixed order, with everything else
 * falling into alphabetical order behind them. Mirrors the runtime's
 * cycle priority in overlay.cpp's scan_layouts() so the launcher dropdown
 * and the on-screen cycle button march in the same direction.
 *
 * Pass a lambda that extracts the *folder name* from your row type — the
 * built-in priority is keyed on the folder, not the human-readable name in
 * layout.json (the latter is for display).
 */
fun <T> builtinFirst(folderName: (T) -> String): Comparator<T> =
    compareBy({
        when (folderName(it)) {
            "default" -> 0
            "numpad"  -> 1
            else      -> 2
        }
    }, { folderName(it).lowercase() })

/**
 * The per-game identifier used for both the runtime's working directory
 * (~/.j2me/<stem>/) and the launcher's config file path. Must be a stable,
 * filesystem-safe basename — on Android the JAR lives behind a SAF URI, so
 * we can't naively reuse the URL-encoded last path segment.
 *
 * [GameConfigDialog] and the per-platform [launchGame] MUST agree, otherwise
 * configs the user sets in the launcher land in a different directory than
 * the runtime reads. Default common impl strips the path/extension; the
 * Android actual sanitises the SAF segment to match what gets written into
 * filesDir/games/<stem>.jar at launch.
 */
expect fun gameStem(entry: GameEntry): String

/**
 * True if the runtime has whatever filesystem access it needs to scan the
 * user's library directly. On Android 11+ this is `MANAGE_EXTERNAL_STORAGE`.
 * On desktop/iOS/web this is always true (no scoped-storage restriction).
 */
expect fun hasFileAccess(): Boolean

/**
 * Open the OS settings page where the user grants the permission gated by
 * [hasFileAccess]. No-op on platforms where the permission is irrelevant.
 */
expect fun requestFileAccess()

/**
 * Mount point for any platform-owned overlay UI (Android folder picker,
 * etc.). Invoked once at the launcher root; no-op on platforms that
 * don't need it.
 */
@androidx.compose.runtime.Composable
expect fun PickerHost()

/** Read this game's saved config from disk, or defaults if missing/malformed. */
expect fun loadGameConfig(stem: String): GameConfig

/** Write the config back. Returns true on success. */
expect fun saveGameConfig(stem: String, config: GameConfig): Boolean

/**
 * Launch [entry] using the native runtime. The lambda is invoked when the
 * runtime exits (or immediately on platforms where launch is fire-and-forget,
 * like Android handing off to a separate Activity).
 *
 * On unsupported platforms (web, iOS until further notice) this throws
 * UnsupportedOperationException so the UI can surface the error.
 */
expect suspend fun launchGame(entry: GameEntry, hideLauncher: (Boolean) -> Unit)
