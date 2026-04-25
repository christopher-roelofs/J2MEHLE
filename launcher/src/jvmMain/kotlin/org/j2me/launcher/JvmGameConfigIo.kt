package org.j2me.launcher

import java.io.File

/**
 * Shared JVM persistence for [GameConfig]. Stored at
 * ``<home>/.j2me/<jar-stem>/config.json`` — the same path the native runtime
 * reads from (see runtime/src/util/game_config.cpp).
 *
 * On Android the home dir resolves to the app's filesDir via the
 * `j2me.home` system property set by the Activity at startup.
 */
internal fun gameConfigHome(): File {
    val override = System.getProperty("j2me.home")
    if (!override.isNullOrBlank()) return File(override)
    return File(System.getProperty("user.home"), ".j2me")
}

internal fun gameConfigFile(stem: String): File =
    File(gameConfigHome(), "$stem/config.json")

internal fun loadGameConfigJvm(stem: String): GameConfig {
    val cfg = GameConfig()
    val f = gameConfigFile(stem)
    if (!f.isFile) return cfg
    val text = runCatching { f.readText() }.getOrNull() ?: return cfg
    Regex(""""resolution"\s*:\s*"([^"]*)"""").find(text)?.let {
        cfg.resolution = it.groupValues[1]
    }
    Regex(""""keypad_layout"\s*:\s*"([^"]*)"""").find(text)?.let {
        cfg.keypadLayout = it.groupValues[1]
    }
    Regex(""""keypad_visible"\s*:\s*(true|false)""").find(text)?.let {
        cfg.keypadVisible = it.groupValues[1] == "true"
    }
    return cfg
}

internal fun saveGameConfigJvm(stem: String, config: GameConfig): Boolean {
    val f = gameConfigFile(stem)
    f.parentFile?.mkdirs()
    val json = buildString {
        append("{\n")
        append("  \"resolution\": ").append(jsonStr(config.resolution)).append(",\n")
        append("  \"keypad_layout\": ").append(jsonStr(config.keypadLayout)).append(",\n")
        append("  \"keypad_visible\": ").append(if (config.keypadVisible) "true" else "false").append("\n")
        append("}\n")
    }
    return runCatching { f.writeText(json); true }.getOrDefault(false)
}

private fun jsonStr(s: String): String =
    '"' + s.replace("\\", "\\\\").replace("\"", "\\\"") + '"'

/** Last-library-folder pointer, persisted as a single line of text. */
internal fun launcherCfgFile(): File = File(gameConfigHome(), "launcher.cfg")

internal fun loadLastLibraryJvm(): String? =
    runCatching { launcherCfgFile().readText().trim().takeIf { File(it).isDirectory } }
        .getOrNull()

internal fun saveLastLibraryJvm(path: String) {
    runCatching {
        val f = launcherCfgFile()
        f.parentFile?.mkdirs()
        f.writeText(path)
    }
}
