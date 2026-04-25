package org.j2me.launcher

import android.content.Intent
import android.net.Uri
import android.os.Bundle
import androidx.activity.ComponentActivity
import androidx.activity.compose.setContent
import androidx.activity.result.ActivityResultLauncher
import androidx.activity.result.contract.ActivityResultContracts
import kotlinx.coroutines.CompletableDeferred

/**
 * Hosts the Compose launcher UI. Owns the SAF directory-picker
 * ActivityResultLauncher; the picker is invoked from a coroutine in
 * [pickDirectory] (commonMain Platform.kt) which awaits the deferred
 * result this activity completes.
 */
class LauncherActivity : ComponentActivity() {

    private lateinit var dirPicker: ActivityResultLauncher<Uri?>
    private var pendingPick: CompletableDeferred<String?>? = null

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)

        // Route the launcher's home dir at the app's filesDir so JvmGameConfigIo
        // can write next to the runtime's expected layout. The native runtime
        // (J2meActivity in runtime/android) sets the same property to the same
        // path on its side.
        System.setProperty("j2me.home", filesDir.absolutePath + "/j2me")

        ActivityHolder.current = this

        dirPicker = registerForActivityResult(ActivityResultContracts.OpenDocumentTree()) { uri ->
            if (uri != null) {
                contentResolver.takePersistableUriPermission(
                    uri,
                    Intent.FLAG_GRANT_READ_URI_PERMISSION,
                )
            }
            pendingPick?.complete(uri?.toString())
            pendingPick = null
        }

        setContent { LauncherApp() }
    }

    override fun onDestroy() {
        if (ActivityHolder.current === this) ActivityHolder.current = null
        super.onDestroy()
    }

    internal suspend fun pickDirectoryInternal(): String? {
        val deferred = CompletableDeferred<String?>()
        pendingPick = deferred
        dirPicker.launch(null)
        return deferred.await()
    }
}

/**
 * Bridge between the Activity (which owns the SAF launcher) and the
 * commonMain `pickDirectory()` expect, which has no access to Context.
 * The Activity registers itself in onCreate and unregisters in onDestroy.
 */
internal object ActivityHolder {
    @Volatile
    var current: LauncherActivity? = null
}
