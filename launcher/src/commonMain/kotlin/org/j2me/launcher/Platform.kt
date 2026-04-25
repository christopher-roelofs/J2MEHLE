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
