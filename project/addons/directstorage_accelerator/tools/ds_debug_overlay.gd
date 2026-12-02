# SPDX-FileCopyrightText: 2026 MediumEffort
# SPDX-License-Identifier: MPL-2.0
#
# This Source Code Form is subject to the terms of the Mozilla Public
# License, v. 2.0. If a copy of the MPL was not distributed with this
# file, You can obtain one at https://mozilla.org/MPL/2.0/.

@tool
extends CanvasLayer

## Opt-in runtime HUD. Instance the companion scene into a game scene to use it.
## The 1 second Timer is deliberate: a per-frame refresh would add measurable
## overhead to frame-time telemetry and log spam to editor-hosted tests.

@export var compact_mode: bool = true
@export var toggle_key: Key = KEY_F3
@export var expand_key: Key = KEY_F4

@onready var _panel: PanelContainer = $Panel
@onready var _title_label: Label = %TitleLabel
@onready var _body_label: RichTextLabel = %BodyLabel
@onready var _refresh_timer: Timer = $RefreshTimer

var _dragging: bool = false
var _drag_offset: Vector2 = Vector2.ZERO
var _has_custom_pos: bool = false


func _ready() -> void:
	if Engine.is_editor_hint():
		_refresh_timer.stop()
		_apply_mode_layout()
		_body_label.text = "Path: Preview | GPU | I/O\nCache: 0.0 MiB | 0 entries\nQueue: 0 | Staging: 0 MiB | 0.0 MB/s"
		return
	_refresh_timer.timeout.connect(_refresh)
	_title_label.gui_input.connect(_on_title_gui_input)
	_apply_mode_layout()
	_refresh()


func _unhandled_key_input(event: InputEvent) -> void:
	if Engine.is_editor_hint():
		return
	var key := event as InputEventKey
	if key == null or not key.pressed or key.echo:
		return
	if toggle_key != KEY_NONE and key.keycode == toggle_key:
		visible = not visible
		if visible:
			_refresh()
		get_viewport().set_input_as_handled()
	elif expand_key != KEY_NONE and key.keycode == expand_key and visible:
		compact_mode = not compact_mode
		_apply_mode_layout()
		_refresh()
		get_viewport().set_input_as_handled()


func _apply_mode_layout() -> void:
	var vp_size := Vector2(1152.0, 648.0)
	if is_inside_tree() and get_viewport() != null:
		vp_size = get_viewport().get_visible_rect().size
	if compact_mode:
		_title_label.text = "DirectStorage HUD (F3 hide | F4 details)"
		_body_label.mouse_filter = Control.MOUSE_FILTER_IGNORE
		_body_label.fit_content = true
		_body_label.scroll_active = false
		_body_label.custom_minimum_size = Vector2(minf(380.0, maxf(220.0, vp_size.x - 40.0)), 0.0)
	else:
		_title_label.text = "DirectStorage Details (F3 hide | F4 compact)"
		_body_label.mouse_filter = Control.MOUSE_FILTER_STOP
		_body_label.fit_content = false
		_body_label.scroll_active = true
		var target_w := minf(520.0, maxf(260.0, vp_size.x - 40.0))
		var target_h := minf(440.0, maxf(200.0, vp_size.y - 80.0))
		_body_label.custom_minimum_size = Vector2(target_w, target_h)
	call_deferred("_fit_panel_to_viewport")


func _on_title_gui_input(event: InputEvent) -> void:
	if event is InputEventMouseButton:
		var mb := event as InputEventMouseButton
		if mb.button_index == MOUSE_BUTTON_LEFT:
			if mb.pressed:
				_dragging = true
				_drag_offset = mb.global_position - _panel.position
			else:
				_dragging = false
			get_viewport().set_input_as_handled()
	elif event is InputEventMouseMotion and _dragging:
		var mm := event as InputEventMouseMotion
		_has_custom_pos = true
		_panel.anchor_left = 0.0
		_panel.anchor_top = 0.0
		_panel.anchor_right = 0.0
		_panel.anchor_bottom = 0.0
		var new_pos := mm.global_position - _drag_offset
		_panel.position = _clamp_pos_to_viewport(new_pos, _panel.size)
		get_viewport().set_input_as_handled()


func _fit_panel_to_viewport() -> void:
	if not is_instance_valid(_panel):
		return
	var min_size := _panel.get_combined_minimum_size()
	if is_inside_tree() and get_viewport() != null:
		var vp_size := get_viewport().get_visible_rect().size
		min_size.x = minf(min_size.x, maxf(200.0, vp_size.x - 20.0))
		min_size.y = minf(min_size.y, maxf(120.0, vp_size.y - 20.0))
	if _has_custom_pos:
		var clamped := _clamp_pos_to_viewport(_panel.position, min_size)
		_panel.offset_left = clamped.x
		_panel.offset_top = clamped.y
		_panel.offset_right = clamped.x + min_size.x
		_panel.offset_bottom = clamped.y + min_size.y
		return
	_panel.offset_right = -10.0
	_panel.offset_bottom = -10.0
	_panel.offset_left = -10.0 - min_size.x
	_panel.offset_top = -10.0 - min_size.y


func _clamp_pos_to_viewport(pos: Vector2, panel_size: Vector2) -> Vector2:
	if not is_inside_tree() or get_viewport() == null:
		return pos
	var vp_size := get_viewport().get_visible_rect().size
	var max_x := maxf(0.0, vp_size.x - panel_size.x)
	var max_y := maxf(0.0, vp_size.y - panel_size.y)
	return Vector2(clampf(pos.x, 0.0, max_x), clampf(pos.y, 0.0, max_y))


func _refresh() -> void:
	if not visible:
		return
	if compact_mode:
		_body_label.text = DSDiagnosticsSnapshot.build_compact_report(self)
	else:
		_body_label.text = DSDiagnosticsSnapshot.build_report(self)
