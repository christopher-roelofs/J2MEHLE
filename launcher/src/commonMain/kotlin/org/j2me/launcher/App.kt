package org.j2me.launcher

import androidx.compose.foundation.ExperimentalFoundationApi
import androidx.compose.foundation.Image
import androidx.compose.foundation.background
import androidx.compose.foundation.combinedClickable
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.PaddingValues
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.lazy.LazyColumn
import androidx.compose.foundation.lazy.items
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.automirrored.filled.ArrowBack
import androidx.compose.material.icons.filled.Folder
import androidx.compose.material.icons.filled.FolderOpen
import androidx.compose.material.icons.filled.MoreVert
import androidx.compose.material.icons.filled.Refresh
import androidx.compose.material.icons.filled.VideogameAsset
import androidx.compose.material3.CenterAlignedTopAppBar
import androidx.compose.material3.ExperimentalMaterial3Api
import androidx.compose.material3.Icon
import androidx.compose.material3.IconButton
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Scaffold
import androidx.compose.material3.SnackbarHost
import androidx.compose.material3.SnackbarHostState
import androidx.compose.material3.Surface
import androidx.compose.material3.Text
import androidx.compose.material3.darkColorScheme
import androidx.compose.runtime.Composable
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.rememberCoroutineScope
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.graphics.FilterQuality
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.unit.dp
import kotlinx.coroutines.launch

/**
 * Top-level launcher composable. Platform entrypoints (Window/Activity/
 * UIViewController/CanvasBasedWindow) wrap this in their native shell.
 *
 * [setLauncherVisible] is desktop-only signalling — when a game launches,
 * desktop hides its window for the duration of the run. Other platforms
 * pass a no-op.
 */
@Composable
fun LauncherApp(setLauncherVisible: (Boolean) -> Unit = {}) {
    MaterialTheme(colorScheme = darkColorScheme()) {
        Surface(color = MaterialTheme.colorScheme.background) {
            LauncherScreen(setLauncherVisible = setLauncherVisible)
            // Platform-owned overlays (Android folder picker etc.). Rendered
            // last so it sits above the launcher screen when present.
            PickerHost()
        }
    }
}

@OptIn(ExperimentalMaterial3Api::class)
@Composable
private fun LauncherScreen(setLauncherVisible: (Boolean) -> Unit) {
    var libraryDir by remember { mutableStateOf(loadLastLibrary()) }
    // Where in the directory tree the user is currently viewing. Diverges
    // from libraryDir when they descend into a subfolder; pops back when
    // they hit the back button. Always null iff libraryDir is null.
    var currentDir by remember { mutableStateOf(libraryDir) }
    var items by remember { mutableStateOf(emptyList<LibraryItem>()) }
    var scanning by remember { mutableStateOf(false) }
    // Bump this to force the scan LaunchedEffect to re-run even when
    // currentDir hasn't changed — Compose state assignment is
    // value-equality, so `currentDir = currentDir` was a no-op. Also bumped
    // when the user returns from the permission grant page so we re-check
    // hasFileAccess() and re-scan.
    var rescanTick by remember { mutableStateOf(0) }
    val fileAccessGranted = remember(rescanTick) { hasFileAccess() }
    val snackbar = remember { SnackbarHostState() }
    val scope = rememberCoroutineScope()

    LaunchedEffect(libraryDir) {
        currentDir = libraryDir
    }

    LaunchedEffect(currentDir, rescanTick) {
        val dir = currentDir ?: return@LaunchedEffect
        scanning = true
        items = scanDir(dir)
        scanning = false
    }

    val canGoBack = libraryDir != null && currentDir != null &&
        !samePath(currentDir!!, libraryDir!!)

    Scaffold(
        snackbarHost = { SnackbarHost(snackbar) },
        topBar = {
            CenterAlignedTopAppBar(
                navigationIcon = {
                    if (canGoBack) {
                        IconButton(onClick = {
                            currentDir = parentDir(currentDir!!) ?: libraryDir
                        }) {
                            Icon(
                                Icons.AutoMirrored.Filled.ArrowBack,
                                contentDescription = "Back",
                            )
                        }
                    }
                },
                title = {
                    val games = items.count { it is LibraryItem.Game }
                    val folders = items.count { it is LibraryItem.Folder }
                    val where = currentDir?.let { leafName(it) } ?: "j2me launcher"
                    val counts = buildString {
                        if (folders > 0) append("$folders folder${if (folders == 1) "" else "s"}")
                        if (games > 0) {
                            if (isNotEmpty()) append(" · ")
                            append("$games game${if (games == 1) "" else "s"}")
                        }
                    }
                    Text(
                        if (counts.isNotEmpty()) "$where · $counts" else where,
                    )
                },
                actions = {
                    IconButton(onClick = {
                        scope.launch {
                            val picked = pickDirectory()
                            if (picked != null) {
                                libraryDir = picked
                                saveLastLibrary(picked)
                            }
                        }
                    }) {
                        Icon(Icons.Default.FolderOpen, contentDescription = "Choose library folder")
                    }
                    IconButton(
                        enabled = currentDir != null && !scanning,
                        onClick = { rescanTick++ },
                    ) {
                        Icon(Icons.Default.Refresh, contentDescription = "Rescan")
                    }
                },
            )
        },
    ) { padding ->
        Box(Modifier.fillMaxSize().padding(padding)) {
            when {
                !fileAccessGranted -> FileAccessPrompt(
                    onGrant = { requestFileAccess() },
                    onRecheck = { rescanTick++ },
                )
                libraryDir == null -> EmptyStatePrompt(onPick = {
                    scope.launch {
                        val picked = pickDirectory()
                        if (picked != null) {
                            libraryDir = picked
                            saveLastLibrary(picked)
                        }
                    }
                })
                scanning -> Box(Modifier.fillMaxSize(), contentAlignment = Alignment.Center) {
                    Text("Scanning…")
                }
                items.isEmpty() -> Box(Modifier.fillMaxSize(), contentAlignment = Alignment.Center) {
                    Text(
                        "Nothing here — ${currentDir ?: ""}",
                        color = MaterialTheme.colorScheme.onSurfaceVariant,
                    )
                }
                else -> LibraryList(
                    items = items,
                    onOpenFolder = { folder -> currentDir = folder },
                    onLaunch = { entry ->
                        scope.launch {
                            try {
                                launchGame(entry, setLauncherVisible)
                            } catch (e: Exception) {
                                snackbar.showSnackbar("Launch failed: ${e.message}")
                            }
                        }
                    },
                )
            }
        }
    }
}

@Composable
private fun FileAccessPrompt(onGrant: () -> Unit, onRecheck: () -> Unit) {
    Column(
        Modifier.fillMaxSize().padding(24.dp),
        verticalArrangement = Arrangement.Center,
        horizontalAlignment = Alignment.CenterHorizontally,
    ) {
        Icon(
            Icons.Default.Folder,
            contentDescription = null,
            tint = MaterialTheme.colorScheme.onSurfaceVariant,
            modifier = Modifier.size(64.dp),
        )
        Spacer(Modifier.height(16.dp))
        Text(
            "Allow file access",
            style = MaterialTheme.typography.titleLarge,
        )
        Spacer(Modifier.height(8.dp))
        Text(
            "Android's Storage Access Framework caches directory listings " +
                "indefinitely on this device — deleted files keep showing " +
                "up. Granting full file access lets the launcher read your " +
                "library directly so it stays in sync with your file " +
                "manager. Tap the button to open settings.",
            color = MaterialTheme.colorScheme.onSurfaceVariant,
            style = MaterialTheme.typography.bodyMedium,
        )
        Spacer(Modifier.height(20.dp))
        Row {
            androidx.compose.material3.FilledTonalButton(onClick = onGrant) {
                Text("Open settings")
            }
            Spacer(Modifier.size(12.dp))
            androidx.compose.material3.OutlinedButton(onClick = onRecheck) {
                Text("I've granted it")
            }
        }
    }
}

@Composable
private fun EmptyStatePrompt(onPick: () -> Unit) {
    Column(
        Modifier.fillMaxSize(),
        verticalArrangement = Arrangement.Center,
        horizontalAlignment = Alignment.CenterHorizontally,
    ) {
        Icon(
            Icons.Default.VideogameAsset,
            contentDescription = null,
            tint = MaterialTheme.colorScheme.onSurfaceVariant,
            modifier = Modifier.size(64.dp),
        )
        Spacer(Modifier.height(16.dp))
        Text(
            "Pick your games folder to get started",
            color = MaterialTheme.colorScheme.onSurfaceVariant,
        )
        Spacer(Modifier.height(8.dp))
        IconButton(onClick = onPick) {
            Icon(Icons.Default.FolderOpen, contentDescription = "Choose library folder")
        }
    }
}

@OptIn(ExperimentalFoundationApi::class)
@Composable
private fun LibraryList(
    items: List<LibraryItem>,
    onOpenFolder: (String) -> Unit,
    onLaunch: (GameEntry) -> Unit,
) {
    val layouts = remember { discoverKeypadLayouts() }
    var configFor by remember { mutableStateOf<GameEntry?>(null) }

    LazyColumn(
        modifier = Modifier.fillMaxSize(),
        contentPadding = PaddingValues(vertical = 8.dp),
    ) {
        items(
            items = items,
            key = { item ->
                when (item) {
                    is LibraryItem.Folder -> "F:" + item.path
                    is LibraryItem.Game -> "G:" + item.entry.jarPath
                }
            },
        ) { item ->
            when (item) {
                is LibraryItem.Folder ->
                    FolderRow(item, onClick = { onOpenFolder(item.path) })
                is LibraryItem.Game ->
                    GameRow(
                        item.entry,
                        onClick = { onLaunch(item.entry) },
                        onConfig = { configFor = item.entry },
                    )
            }
        }
    }

    configFor?.let { entry ->
        GameConfigDialog(
            entry = entry,
            layouts = layouts,
            onDismiss = { configFor = null },
        )
    }
}

@OptIn(ExperimentalFoundationApi::class)
@Composable
private fun FolderRow(folder: LibraryItem.Folder, onClick: () -> Unit) {
    Row(
        modifier = Modifier
            .fillMaxWidth()
            .combinedClickable(onClick = onClick)
            .padding(horizontal = 16.dp, vertical = 10.dp),
        verticalAlignment = Alignment.CenterVertically,
    ) {
        Box(
            modifier = Modifier
                .size(48.dp)
                .background(
                    MaterialTheme.colorScheme.surfaceVariant,
                    RoundedCornerShape(8.dp),
                ),
            contentAlignment = Alignment.Center,
        ) {
            Icon(
                Icons.Default.Folder,
                contentDescription = null,
                tint = MaterialTheme.colorScheme.onSurfaceVariant,
            )
        }
        Spacer(Modifier.size(14.dp))
        Column(Modifier.fillMaxWidth()) {
            Text(
                folder.displayName,
                style = MaterialTheme.typography.titleMedium,
                fontWeight = FontWeight.SemiBold,
            )
            Text(
                "Folder",
                style = MaterialTheme.typography.bodySmall,
                color = MaterialTheme.colorScheme.onSurfaceVariant,
            )
        }
    }
}

@OptIn(ExperimentalFoundationApi::class)
@Composable
private fun GameRow(
    entry: GameEntry,
    onClick: () -> Unit,
    onConfig: () -> Unit,
) {
    Row(
        modifier = Modifier
            .fillMaxWidth()
            .combinedClickable(onClick = onClick)
            .padding(horizontal = 16.dp, vertical = 10.dp),
        verticalAlignment = Alignment.CenterVertically,
    ) {
        GameIcon(entry)
        Spacer(Modifier.size(14.dp))
        Column(Modifier.weight(1f)) {
            Text(
                entry.displayTitle,
                style = MaterialTheme.typography.titleMedium,
                fontWeight = FontWeight.SemiBold,
            )
            val subtitle = buildString {
                entry.vendor?.let { append(it) }
                entry.version?.let {
                    if (isNotEmpty()) append(" · ")
                    append(it)
                }
            }
            if (subtitle.isNotEmpty()) {
                Text(
                    subtitle,
                    style = MaterialTheme.typography.bodySmall,
                    color = MaterialTheme.colorScheme.onSurfaceVariant,
                )
            }
        }
        IconButton(onClick = onConfig) {
            Icon(
                Icons.Default.MoreVert,
                contentDescription = "Game settings",
                tint = MaterialTheme.colorScheme.onSurfaceVariant,
            )
        }
    }
}

@Composable
private fun GameIcon(entry: GameEntry) {
    Box(
        modifier = Modifier
            .size(48.dp)
            .background(
                MaterialTheme.colorScheme.surfaceVariant,
                RoundedCornerShape(8.dp),
            ),
        contentAlignment = Alignment.Center,
    ) {
        val icon = entry.icon
        if (icon != null) {
            Image(
                bitmap = icon,
                contentDescription = null,
                modifier = Modifier.size(36.dp),
                filterQuality = FilterQuality.None,
            )
        } else {
            Icon(
                Icons.Default.VideogameAsset,
                contentDescription = null,
                tint = MaterialTheme.colorScheme.onSurfaceVariant,
            )
        }
    }
}
