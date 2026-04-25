package org.j2me.launcher

import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.setValue
import androidx.compose.ui.unit.dp
import androidx.compose.ui.window.Window
import androidx.compose.ui.window.application
import androidx.compose.ui.window.rememberWindowState

/**
 * Desktop entrypoint. Visibility is state-driven so the launcher can hide
 * itself for the duration of a game run — see [launchGame].
 */
fun main() = application {
    val windowState = rememberWindowState(width = 960.dp, height = 720.dp)
    var launcherVisible by remember { mutableStateOf(true) }
    Window(
        onCloseRequest = ::exitApplication,
        title = "j2me launcher",
        state = windowState,
        visible = launcherVisible,
    ) {
        LauncherApp(setLauncherVisible = { launcherVisible = it })
    }
}
