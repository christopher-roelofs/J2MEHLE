package org.j2me.launcher

import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.filled.ArrowDropDown
import androidx.compose.material3.AlertDialog
import androidx.compose.material3.DropdownMenu
import androidx.compose.material3.DropdownMenuItem
import androidx.compose.material3.ExperimentalMaterial3Api
import androidx.compose.material3.Icon
import androidx.compose.material3.IconButton
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.OutlinedTextField
import androidx.compose.material3.Switch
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

@OptIn(ExperimentalMaterial3Api::class)
@Composable
fun GameConfigDialog(
    entry: GameEntry,
    layouts: List<String>,
    onDismiss: () -> Unit,
) {
    val stem = gameStem(entry)
    val initial = remember(stem) { loadGameConfig(stem) }

    var resolution by remember { mutableStateOf(initial.resolution) }
    // Empty saved layout (first time, or user wiped it) → pre-select the
    // first discovered layout instead of leaving the dropdown blank. The
    // runtime makes the same choice (index 0 of scan_layouts), so this
    // keeps the dialog and the cycle button in sync.
    var layout by remember {
        mutableStateOf(initial.keypadLayout.ifEmpty { layouts.firstOrNull().orEmpty() })
    }
    var visible by remember { mutableStateOf(initial.keypadVisible) }
    var transparentKey by remember { mutableStateOf(initial.transparentColorKey) }
    var phoneType by remember { mutableStateOf(initial.phoneType) }
    var softkeySwap by remember { mutableStateOf(initial.softkeySwap) }

    AlertDialog(
        onDismissRequest = onDismiss,
        title = { Text(entry.displayTitle) },
        text = {
            Column {
                LabeledField("Resolution") {
                    DropdownPicker(resolution, COMMON_RESOLUTIONS) { resolution = it }
                }
                Spacer(Modifier.height(12.dp))
                LabeledField("Keypad layout") {
                    DropdownPicker(layout, layouts) { layout = it }
                }
                Spacer(Modifier.height(12.dp))
                Row(verticalAlignment = Alignment.CenterVertically) {
                    Text("Show keypad on launch", Modifier.weight(1f))
                    Switch(checked = visible, onCheckedChange = { visible = it })
                }
                Spacer(Modifier.height(12.dp))
                LabeledField("Transparent color (PNG fallback)") {
                    DropdownPicker(
                        selected = TRANSPARENT_COLOR_OPTIONS
                            .firstOrNull { it.value.equals(transparentKey, ignoreCase = true) }
                            ?.label
                            ?: "Magic pink",
                        options = TRANSPARENT_COLOR_OPTIONS.map { it.label },
                    ) { label ->
                        transparentKey = TRANSPARENT_COLOR_OPTIONS
                            .firstOrNull { it.label == label }
                            ?.value
                            ?: "0xFF00FF"
                    }
                }
                Spacer(Modifier.height(12.dp))
                LabeledField("Phone type") {
                    DropdownPicker(
                        selected = PHONE_TYPE_OPTIONS
                            .firstOrNull { it.value == phoneType }
                            ?.label ?: "Default",
                        options = PHONE_TYPE_OPTIONS.map { it.label },
                    ) { label ->
                        phoneType = PHONE_TYPE_OPTIONS
                            .firstOrNull { it.label == label }
                            ?.value ?: "default"
                    }
                }
                Spacer(Modifier.height(12.dp))
                Row(verticalAlignment = Alignment.CenterVertically) {
                    Column(Modifier.weight(1f)) {
                        Text("Swap softkeys")
                        Text(
                            "For games (e.g. Anno 1503) that read LEFT=-7 / RIGHT=-6.",
                            style = MaterialTheme.typography.labelSmall,
                        )
                    }
                    Switch(checked = softkeySwap, onCheckedChange = { softkeySwap = it })
                }
            }
        },
        confirmButton = {
            TextButton(onClick = {
                saveGameConfig(
                    stem,
                    GameConfig(
                        resolution.trim().ifEmpty { "auto" },
                        // Empty layout = let runtime use whatever index 0 is
                        // after scanning. Don't burn a hardcoded fallback name
                        // here — the runtime drops back to the first layout.
                        layout.trim(),
                        visible,
                        transparentKey.trim().ifEmpty { "0xFF00FF" },
                        phoneType.trim().ifEmpty { "default" },
                        softkeySwap,
                    ),
                )
                onDismiss()
            }) { Text("Save") }
        },
        dismissButton = {
            TextButton(onClick = onDismiss) { Text("Cancel") }
        },
    )
}

// Magic pink is the de-facto Nokia / Gameloft / Sony Ericsson convention,
// and just about every J2ME title that relies on a colour key uses it.
// "Off" is the escape hatch for games whose art genuinely contains opaque
// 0xFF00FF as a visible colour.
private data class TransparentColorOption(val label: String, val value: String)
private val TRANSPARENT_COLOR_OPTIONS = listOf(
    TransparentColorOption("Magic pink (0xFF00FF)", "0xFF00FF"),
    TransparentColorOption("Off",                   "off"),
)

// Vendor profiles. The runtime maps each to a microedition.platform string
// the game reads via System.getProperty, plus a SDL→MIDP key code table
// (so e.g. a Sony Ericsson title's d-pad keymap matches what its bytecode
// actually checks for). Mirrors the dropdown freej2me-plus exposes.
private data class PhoneTypeOption(val label: String, val value: String)
private val PHONE_TYPE_OPTIONS = listOf(
    PhoneTypeOption("Default",         "default"),
    PhoneTypeOption("Nokia",           "nokia"),
    PhoneTypeOption("Sony Ericsson",   "sony-ericsson"),
    PhoneTypeOption("Samsung",         "samsung"),
    PhoneTypeOption("Motorola",        "motorola"),
    PhoneTypeOption("MIDP1",           "midp1"),
)

private val COMMON_RESOLUTIONS = listOf(
    "auto",
    "96x65", "101x64", "101x80",
    "128x128", "130x130",
    "120x160", "128x160",
    "132x176",
    "208x173", "176x208", "176x220", "220x176", "208x208",
    "180x320", "320x180",
    "240x240",
    "208x320", "240x320", "320x240",
    "240x400", "400x240",
    "240x432", "240x480",
    "360x360",
    "352x416",
    "360x640", "640x360",
    "640x480",
    "345x800", "800x345",
    "480x800", "800x480",
)

@Composable
private fun LabeledField(label: String, content: @Composable () -> Unit) {
    Column {
        Text(label, style = MaterialTheme.typography.labelMedium)
        Spacer(Modifier.height(4.dp))
        content()
    }
}

@Composable
private fun DropdownPicker(
    selected: String,
    options: List<String>,
    onPick: (String) -> Unit,
) {
    var open by remember { mutableStateOf(false) }
    Box(Modifier.fillMaxWidth()) {
        OutlinedTextField(
            value = selected,
            onValueChange = onPick,
            singleLine = true,
            trailingIcon = {
                IconButton(onClick = { open = !open }) {
                    Icon(Icons.Default.ArrowDropDown, contentDescription = "Open layouts")
                }
            },
            modifier = Modifier.fillMaxWidth(),
        )
        DropdownMenu(
            expanded = open,
            onDismissRequest = { open = false },
        ) {
            options.forEach { name ->
                DropdownMenuItem(
                    text = { Text(name) },
                    onClick = {
                        onPick(name)
                        open = false
                    },
                )
            }
        }
    }
}
