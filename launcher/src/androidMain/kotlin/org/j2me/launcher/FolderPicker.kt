package org.j2me.launcher

import androidx.compose.foundation.ExperimentalFoundationApi
import androidx.compose.foundation.combinedClickable
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.lazy.LazyColumn
import androidx.compose.foundation.lazy.items
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.automirrored.filled.ArrowBack
import androidx.compose.material.icons.filled.Folder
import androidx.compose.material3.AlertDialog
import androidx.compose.material3.Icon
import androidx.compose.material3.IconButton
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Text
import androidx.compose.material3.TextButton
import androidx.compose.runtime.Composable
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.unit.dp
import java.io.File

/**
 * Filesystem-backed folder picker. With MANAGE_EXTERNAL_STORAGE granted we
 * walk java.io.File directly, so the listing is always live (no
 * DocumentsProvider cache, no .trashed-* phantoms). User navigates by
 * tapping subfolders, ascends with the back arrow, and confirms with
 * "Use this folder".
 */
@OptIn(ExperimentalFoundationApi::class)
@Composable
fun FolderPickerDialog(request: PickerRequest) {
    var current by remember(request) { mutableStateOf(File(request.start)) }
    val children = remember(current) {
        current.listFiles()
            ?.filter { it.isDirectory && !it.name.startsWith(".") }
            ?.sortedBy { it.name.lowercase() }
            .orEmpty()
    }
    val parent = current.parentFile
        ?.takeIf { it.isDirectory && it.canRead() }

    AlertDialog(
        onDismissRequest = { request.complete(null) },
        title = {
            Row(verticalAlignment = Alignment.CenterVertically) {
                if (parent != null) {
                    IconButton(onClick = { current = parent }) {
                        Icon(
                            Icons.AutoMirrored.Filled.ArrowBack,
                            contentDescription = "Up",
                        )
                    }
                }
                Text(
                    current.absolutePath,
                    style = MaterialTheme.typography.titleSmall,
                    modifier = Modifier.padding(start = if (parent != null) 0.dp else 12.dp),
                )
            }
        },
        text = {
            if (children.isEmpty()) {
                Text(
                    "No subfolders",
                    color = MaterialTheme.colorScheme.onSurfaceVariant,
                )
            } else {
                LazyColumn(
                    modifier = Modifier.fillMaxWidth().height(360.dp),
                    verticalArrangement = Arrangement.Top,
                ) {
                    items(items = children, key = { it.absolutePath }) { folder ->
                        Row(
                            modifier = Modifier
                                .fillMaxWidth()
                                .combinedClickable(onClick = { current = folder })
                                .padding(horizontal = 8.dp, vertical = 10.dp),
                            verticalAlignment = Alignment.CenterVertically,
                        ) {
                            Icon(
                                Icons.Default.Folder,
                                contentDescription = null,
                                tint = MaterialTheme.colorScheme.onSurfaceVariant,
                            )
                            Spacer(Modifier.size(12.dp))
                            Text(folder.name)
                        }
                    }
                }
            }
        },
        confirmButton = {
            TextButton(onClick = { request.complete(current.absolutePath) }) {
                Text("Use this folder")
            }
        },
        dismissButton = {
            TextButton(onClick = { request.complete(null) }) {
                Text("Cancel")
            }
        },
    )
}
