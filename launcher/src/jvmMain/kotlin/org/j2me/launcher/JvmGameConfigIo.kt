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
    Regex(""""transparent_color_key"\s*:\s*(-?\d+)""").find(text)?.let {
        val raw = it.groupValues[1].toIntOrNull()
        cfg.transparentColorKey = when {
            raw == null     -> "0xFF00FF"
            raw < 0         -> "off"
            else            -> "0x" + raw.toString(16).uppercase().padStart(6, '0')
        }
    }
    Regex(""""phone_type"\s*:\s*"([^"]*)"""").find(text)?.let {
        cfg.phoneType = it.groupValues[1].ifBlank { "default" }
    }
    Regex(""""softkey_swap"\s*:\s*(true|false)""").find(text)?.let {
        cfg.softkeySwap = it.groupValues[1] == "true"
    }
    return cfg
}

internal fun saveGameConfigJvm(stem: String, config: GameConfig): Boolean {
    val f = gameConfigFile(stem)
    f.parentFile?.mkdirs()
    val parsedKey = parseColorKey(config.transparentColorKey)
    val json = buildString {
        append("{\n")
        append("  \"resolution\": ").append(jsonStr(config.resolution)).append(",\n")
        append("  \"keypad_layout\": ").append(jsonStr(config.keypadLayout)).append(",\n")
        append("  \"keypad_visible\": ").append(if (config.keypadVisible) "true" else "false").append(",\n")
        append("  \"transparent_color_key\": ").append(parsedKey).append(",\n")
        append("  \"phone_type\": ").append(jsonStr(config.phoneType)).append(",\n")
        append("  \"softkey_swap\": ").append(if (config.softkeySwap) "true" else "false").append("\n")
        append("}\n")
    }
    return runCatching { f.writeText(json); true }.getOrDefault(false)
}

private fun jsonStr(s: String): String =
    '"' + s.replace("\\", "\\\\").replace("\"", "\\\"") + '"'

/** Parse a user-entered colour key into the int the runtime stores in
 *  config.json. Accepts "0xRRGGBB", "RRGGBB", "#RRGGBB", or "off"/empty
 *  (→ -1, disables the fallback). Falls back to magic pink if unparsable. */
private fun parseColorKey(s: String): Int {
    val trimmed = s.trim().lowercase()
    if (trimmed.isEmpty() || trimmed == "off" || trimmed == "none" || trimmed == "-1")
        return -1
    val hex = trimmed.removePrefix("0x").removePrefix("#")
    return hex.toIntOrNull(16) ?: 0xFF00FF
}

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
