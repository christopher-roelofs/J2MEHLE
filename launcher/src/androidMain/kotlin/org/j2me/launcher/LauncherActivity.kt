package org.j2me.launcher

import android.os.Bundle
import androidx.activity.ComponentActivity
import androidx.activity.compose.setContent
import androidx.compose.runtime.mutableStateOf

/**
 * Hosts the Compose launcher UI. We no longer use the system Storage
 * Access Framework — with MANAGE_EXTERNAL_STORAGE granted we can read
 * the filesystem directly, and the SAF picker has cache issues that
 * show deleted files. Instead the launcher renders its own folder
 * picker via [pickerRequest]; pickDirectory (commonMain Platform.kt)
 * flips this state on, the Compose UI shows the picker, and the
 * picker dismisses by writing the chosen path back through the
 * [pickerRequest.complete] callback.
 */
class LauncherActivity : ComponentActivity() {

    /** When non-null, the launcher UI shows a folder-picker dialog
     *  rooted at the current value's `start` path. The dialog completes
     *  by invoking `complete(path)` (or `complete(null)` on cancel). */
    val pickerRequest = mutableStateOf<PickerRequest?>(null)

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)

        // Route the launcher's "home" at filesDir/.j2me — the same path the
        // native runtime resolves $HOME/.j2me to (HOME=filesDir on Android).
        // Without the leading dot the launcher and runtime would write to
        // sibling directories and per-game configs wouldn't reach the runtime.
        System.setProperty("j2me.home", filesDir.absolutePath + "/.j2me")

        ActivityHolder.current = this

        setContent { LauncherApp() }
    }

    override fun onDestroy() {
        if (ActivityHolder.current === this) ActivityHolder.current = null
        super.onDestroy()
    }
}

/** A pending folder-picker request — owned by [LauncherActivity] state, read by
 *  the Compose UI to know whether to show the picker dialog. */
data class PickerRequest(
    val start: String,
    val complete: (String?) -> Unit,
)

/**
 * Bridge between the Activity (which owns the SAF launcher) and the
 * commonMain `pickDirectory()` expect, which has no access to Context.
 * The Activity registers itself in onCreate and unregisters in onDestroy.
 */
internal object ActivityHolder {
    @Volatile
    var current: LauncherActivity? = null
}
