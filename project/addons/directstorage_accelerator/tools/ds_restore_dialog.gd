# SPDX-FileCopyrightText: 2026 MediumEffort
# SPDX-License-Identifier: MPL-2.0
#
# This Source Code Form is subject to the terms of the Mozilla Public
# License, v. 2.0. If a copy of the MPL was not distributed with this
# file, You can obtain one at https://mozilla.org/MPL/2.0/.

@tool
extends ConfirmationDialog

## One prompt for all DSGD sidecars that Godot rewrote while the addon was off.
## The dialog layout lives in ds_restore_dialog.tscn; this script only fills in
## the dynamic text and forwards the declarative button signal.

signal open_migration_requested

const MAX_SAMPLE_LINES: int = 5


func configure(count: int, paths: PackedStringArray) -> void:
	var lines := PackedStringArray()
	for i in mini(paths.size(), MAX_SAMPLE_LINES):
		lines.append(paths[i])
	if paths.size() > MAX_SAMPLE_LINES:
		lines.append("... and %d more" % [paths.size() - MAX_SAMPLE_LINES])
	var sample := "\n".join(lines)
	dialog_text = (
		"Godot replaced these DirectStorage imports with its built-in importer while the addon was disabled.\n\n"
		+ "%d asset(s) can be restored with their original settings.\n\n" % count
		+ sample
	)


func _on_migration_button_pressed() -> void:
	hide()
	open_migration_requested.emit()
