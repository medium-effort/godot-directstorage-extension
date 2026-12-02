# SPDX-FileCopyrightText: 2026 MediumEffort
# SPDX-License-Identifier: MPL-2.0
#
# This Source Code Form is subject to the terms of the Mozilla Public
# License, v. 2.0. If a copy of the MPL was not distributed with this
# file, You can obtain one at https://mozilla.org/MPL/2.0/.

@tool
extends CanvasLayer
class_name DSGDDebugOverlay

## Wrapper node for the DirectStorage runtime debug HUD.
## Add via Create New Node (Ctrl+A) -> DSGDDebugOverlay, or instance
## ds_debug_overlay.tscn directly via Instantiate Child Scene.

const _OVERLAY_SCENE := preload("uid://kwfu8iijqsry")

@export var compact_mode: bool = true:
	set(value):
		compact_mode = value
		if is_instance_valid(_inner):
			_inner.set("compact_mode", value)
			if _inner.is_node_ready():
				_inner.call("_apply_mode_layout")
				_inner.call("_refresh")

@export var toggle_key: Key = KEY_F3:
	set(value):
		toggle_key = value
		if is_instance_valid(_inner):
			_inner.set("toggle_key", value)

@export var expand_key: Key = KEY_F4:
	set(value):
		expand_key = value
		if is_instance_valid(_inner):
			_inner.set("expand_key", value)

var _inner: CanvasLayer = null


func _ready() -> void:
	_inner = _OVERLAY_SCENE.instantiate() as CanvasLayer
	_inner.layer = layer
	_inner.visible = visible
	_inner.set("compact_mode", compact_mode)
	_inner.set("toggle_key", toggle_key)
	_inner.set("expand_key", expand_key)
	# Leave _inner.owner unset so it previews in-editor without being saved into user scenes.
	add_child(_inner)
