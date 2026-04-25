package org.j2me.launcher

import java.io.File

/**
 * Resolution + invocation of the native j2me runtime binary on Desktop.
 * Spawns the runtime as a subprocess and redirects stdio to the launcher.
 */
internal object LaunchRuntime {
    fun findRuntime(): File? {
        System.getenv("J2ME_RUNTIME")?.let {
            val f = File(it)
            if (f.canExecute()) return f
        }
        val candidates = listOf(
            // Repo-relative (launcher/.. is j2me root)
            "../runtime/build/j2me",
            "../runtime/build-release/j2me",
            "../runtime/build-prof/j2me",
            // CWD-relative fallbacks
            "runtime/build/j2me",
            "runtime/build-release/j2me",
            "runtime/build-prof/j2me",
        )
        for (c in candidates) {
            val f = File(c).canonicalFile
            if (f.isFile && f.canExecute()) return f
        }
        return File("j2me")
    }

    fun launch(game: GameEntry): Process {
        val runtime = findRuntime()
            ?: error("could not locate j2me runtime binary (set J2ME_RUNTIME)")
        // The runtime now reads MIDlet-1 from the JAR manifest itself, so the
        // class arg is redundant. Pass it anyway for parity with manual CLI use
        // — explicit always wins, and skipping it would silently mask a manifest
        // mismatch if one ever showed up.
        val cmd = listOf(
            runtime.absolutePath,
            game.jarPath,
            game.midletClass,
        )
        return ProcessBuilder(cmd)
            .redirectOutput(ProcessBuilder.Redirect.INHERIT)
            .redirectError(ProcessBuilder.Redirect.INHERIT)
            .directory(runtime.parentFile)
            .apply { environment()["ASAN_OPTIONS"] = "detect_leaks=0" }
            .start()
    }
}
