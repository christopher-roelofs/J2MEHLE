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
    // Empty default means "no preference" — the runtime falls back to the
    // first layout returned by scan_layouts(), and the launcher dialog
    // pre-selects the first entry of discoverKeypadLayouts(). Avoids
    // hardcoding a folder name here that may or may not exist on disk.
    var keypadLayout: String = "",
    var keypadVisible: Boolean = true,
    // Transparent-colour-key for the PNG decoder fallback. Format is a
    // 0xRRGGBB hex string; "off" disables. Default magic pink (0xFF00FF)
    // covers most Nokia-S40 / Gameloft titles whose tRNS chunks libpng
    // rejects. Stored as a string so the launcher's text field can edit
    // it freely; the JVM IO layer parses to int when writing config.json.
    var transparentColorKey: String = "0xFF00FF",
    // Vendor profile the game is emulated against. Drives both the
    // microedition.platform system property the game queries and the
    // SDL→MIDP key code mapping (so a Sony Ericsson title gets the
    // SE-specific d-pad codes its key tables expect, instead of MIDP
    // standard -1..-5). Values: "default", "nokia", "sony-ericsson",
    // "samsung", "motorola", "midp1".
    var phoneType: String = "default",
    // Per-game softkey swap: a few titles (Anno 1503's Nokia S40 build
    // is the canonical example) hardcode their key map with LEFT and
    // RIGHT softkeys reversed — they expect LEFT to deliver -7 and
    // RIGHT to deliver -6. Enable for those, leave off for everyone
    // else. The native runtime reads "softkey_swap" from config.json.
    var softkeySwap: Boolean = false,
)

/** The JAR stem used for both the config and RMS dirs ("Foo Game.jar" → "Foo Game"). */
fun jarStem(jarPath: String): String {
    val base = jarPath.substringAfterLast('/').substringAfterLast('\\')
    val dot = base.lastIndexOf('.')
    return if (dot > 0) base.substring(0, dot) else base
}
