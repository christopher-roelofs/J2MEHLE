package org.j2me.launcher

/**
 * Per-game preferences. Same shape the native runtime reads from
 * ``<home>/.j2me/<jar-stem>/config.json`` — see runtime/src/util/game_config.cpp.
 *
 * Persistence is platform-specific (see [loadGameConfig] / [saveGameConfig]).
 * The schema is three keys, so we hand-roll JSON in the actuals rather than
 * pull in a serialization library.
 */
data class GameConfig(
    var resolution: String = "auto",
    var keypadLayout: String = "minimal",
    var keypadVisible: Boolean = true,
)

/** The JAR stem used for both the config and RMS dirs ("Foo Game.jar" → "Foo Game"). */
fun jarStem(jarPath: String): String {
    val base = jarPath.substringAfterLast('/').substringAfterLast('\\')
    val dot = base.lastIndexOf('.')
    return if (dot > 0) base.substring(0, dot) else base
}
