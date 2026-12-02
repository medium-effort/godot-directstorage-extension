# SPDX-FileCopyrightText: 2026 MediumEffort
# SPDX-License-Identifier: MPL-2.0
#
# This Source Code Form is subject to the terms of the Mozilla Public
# License, v. 2.0. If a copy of the MPL was not distributed with this
# file, You can obtain one at https://mozilla.org/MPL/2.0/.

@tool
extends Window

## Fallback Window host for DSDiagnosticsPanel on Godot versions prior to 4.7
## where EditorDock is unavailable.

@onready var _panel: Control = %Panel


func _ready() -> void:
	close_requested.connect(hide)
	_panel.close_requested.connect(hide)


func _unhandled_key_input(event: InputEvent) -> void:
	if not visible:
		return
	var key := event as InputEventKey
	if key == null or not key.pressed or key.echo:
		return
	if key.keycode == KEY_ESCAPE:
		hide()
		get_viewport().set_input_as_handled()


func open() -> void:
	# A Window root becomes ready on the next frame after add_child().
	if not is_node_ready():
		await ready
	_panel.call("refresh")
	popup_centered()
