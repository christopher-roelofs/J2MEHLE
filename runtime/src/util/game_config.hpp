#pragma once
// Per-game preferences loaded from ~/.j2me/<jar-stem>/config.json. Each
// JAR gets its own file — same directory tree that RMS saves already
// live under. First-run creates a file populated with defaults so users
// have something concrete to edit.
//
// Scope today: resolution + on-screen keypad prefs. New fields are
// straightforward to add: extend the struct, extend load()/save().

#include <optional>
#include <string>

struct GameConfig {
    // "176x208" or "auto". "auto" = let the runtime derive (boxal.inf
    // hint, manifest Nokia-MIDlet-Original-Display-Size, or default
    // 240×320). Case-insensitive; the parser tolerates leading/trailing
    // whitespace.
    std::string resolution = "auto";

    // Folder name under runtime/assets/keypad/layouts/ to start with.
    // Layout cycle still works at runtime — this is just the initial
    // choice. Empty string means "whatever layout index 0 is".
    // Empty default = "no preference" — the runtime falls back to the
    // first layout returned by scan_layouts(), and the launcher's config
    // dropdown pre-selects the first entry of discoverKeypadLayouts().
    // Hardcoding a folder name here would override whatever the user set
    // as their preferred default once the runtime auto-writes the file
    // on first launch.
    std::string keypad_layout = "";

    // On-screen keypad starts visible. The user can tap the ▲ chevron
    // or press Tab at any time to collapse it to a thin strip.
    bool keypad_visible = true;

    // Per-game transparent-color key used by the PNG decoder fallback
    // when libpng rejects a malformed tRNS chunk. Many Nokia-S40 /
    // Gameloft titles ship with broken transparency that our loader
    // patches up by treating one specific opaque RGB as transparent.
    // Default is the magic-pink convention (0xFF00FF). Set to -1 to
    // disable the fallback for games that legitimately use that color
    // as visible art. Stored as a 0xRRGGBB int; alpha is implicit
    // (the match is for fully-opaque pixels only).
    int transparent_color_key = 0xFF00FF;

    // Vendor profile the game is emulated against. Drives the
    // microedition.platform System property (games branch on this) and
    // the SDL→MIDP key-code mapping in display.cpp (so a Sony Ericsson
    // title's d-pad emits the SE-specific codes its bytecode expects).
    // Values: "default", "nokia", "sony-ericsson", "samsung",
    // "motorola", "midp1".
    std::string phone_type = "default";

    // Some games hardcode their softkey codes the wrong way around —
    // Anno 1503 (Nokia S40 build) reads its key map from /res.raw and
    // expects LEFT soft = -7, RIGHT soft = -6, which is the inverse of
    // every other Nokia title we've tested. When true, the keypad's
    // -6 button delivers -7 instead and vice versa.
    bool softkey_swap = false;

    // Landscape presentation (see Display::set_landscape). `background` is
    // an image path, absolute or relative to this config's directory;
    // empty = ambient stretch of the game frame.
    bool landscape = false;
    std::string background = "";

    // Resolve the config file path for a given JAR stem. Does not
    // create the file. Returns "" if $HOME isn't set.
    static std::string path_for(const std::string& jar_stem);

    // Load a config from disk for the given JAR stem. Missing file,
    // unreadable file, or parse errors all return a default-constructed
    // config (callers still get sensible values). Malformed fields are
    // silently reset to their defaults.
    static GameConfig load(const std::string& jar_stem);

    // Write current state to disk, creating the parent directory if
    // needed. Returns true on success. Safe to call repeatedly — writes
    // are complete, no partial file left behind on error.
    bool save(const std::string& jar_stem) const;

    // Parse the "resolution" field into width/height. Returns nullopt
    // if the field is "auto" or malformed (caller keeps existing res).
    std::optional<std::pair<int, int>> parsed_resolution() const;
};
