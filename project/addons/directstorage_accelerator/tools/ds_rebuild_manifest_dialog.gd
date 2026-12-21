# SPDX-FileCopyrightText: 2026 MediumEffort
# SPDX-License-Identifier: MPL-2.0
#
# This Source Code Form is subject to the terms of the Mozilla Public
# License, v. 2.0. If a copy of the MPL was not distributed with this
# file, You can obtain one at https://mozilla.org/MPL/2.0/.

@tool
extends AcceptDialog

## Slice-per-frame progress dialog for rebuilding the DirectStorage import
## manifest from Project > Tools > dsgd Tools... (DirectStorage).
##
## Processes a small time budget of assets per frame so large projects with
## hundreds or thousands of textures keep the editor responsive instead of
## freezing while computing MD5 hashes.

const LOG_PREFIX: String = "[dsgd Extension] "
const MANIFEST = preload("uid://bpvs13oyasrxr")
const FRAME_BUDGET_USEC: int = 8000
const DIALOG_SIZE := Vector2i(520, 175)

@onready var _status_label: Label = %StatusLabel
@onready var _progress_bar: ProgressBar = %ProgressBar
@onready var _detail_label: Label = %DetailLabel

var _cancel_button: Button = null
var _running: bool = false
var _candidates: Array[Dictionary] = []
var _index: int = 0
var _data: Dictionary = {}


func _ready() -> void:
	_cancel_button = add_button("Cancel", false, "cancel")
	custom_action.connect(_on_custom_action)
	close_requested.connect(_on_close_requested)
	wrap_controls = false
	set_process(false)
	_set_running_ui(false)


func open() -> void:
	if not is_node_ready():
		await ready
	_apply_dialog_size()
	show()
	call_deferred("_center_in_editor")
	call_deferred("_begin_rebuild")


func _begin_rebuild() -> void:
	if _running:
		return
	_status_label.text = "Scanning project for DirectStorage imports..."
	_detail_label.text = ""
	_progress_bar.min_value = 0.0
	_progress_bar.max_value = 1.0
	_progress_bar.value = 0.0
	_set_running_ui(true)

	# Defer one frame so the scanning state renders before CORE.scan() runs.
	await get_tree().process_frame
	if not is_inside_tree() or not visible:
		_set_running_ui(false)
		return

	_candidates = MANIFEST.collect_seed_candidates()
	_data = MANIFEST._blank()
	_index = 0
	_progress_bar.max_value = float(maxi(1, _candidates.size()))
	_progress_bar.value = 0.0

	if _candidates.is_empty():
		_finish_rebuild()
		return

	_running = true
	_status_label.text = "Rebuilding import manifest (0 / %d)..." % _candidates.size()
	set_process(true)


func _process(_delta: float) -> void:
	if not _running:
		set_process(false)
		return

	var total := _candidates.size()
	var start_usec := Time.get_ticks_usec()
	while _index < total:
		var entry: Dictionary = _candidates[_index]
		MANIFEST.record_seed_candidate(_data, entry)
		_index += 1
		if _index < total and (Time.get_ticks_usec() - start_usec) >= FRAME_BUDGET_USEC:
			break

	_progress_bar.value = float(_index)
	_status_label.text = "Rebuilding import manifest (%d / %d)..." % [_index, total]
	if _index > 0 and _index <= total:
		_detail_label.text = String(_candidates[_index - 1].get("source", ""))

	if _index >= total:
		_running = false
		set_process(false)
		_finish_rebuild()


func _finish_rebuild() -> void:
	var count := (_data.get("entries", {}) as Dictionary).size()
	var err: int = MANIFEST.save_manifest(_data)
	_set_running_ui(false)
	_candidates.clear()
	_data = {}

	if err != OK:
		_status_label.text = "Could not save import manifest."
		_detail_label.text = error_string(err)
		push_error(LOG_PREFIX + "Could not rebuild the import ledger (%s)." % error_string(err))
		return

	_progress_bar.max_value = float(maxi(1, count))
	_progress_bar.value = float(maxi(1, count))
	_status_label.text = "Import manifest rebuilt with %d asset(s)." % count
	_detail_label.text = "Saved successfully."
	print(LOG_PREFIX + "Import ledger rebuilt with %d asset(s)." % count)


func _cancel_rebuild() -> void:
	if not _running:
		return
	_running = false
	set_process(false)
	_candidates.clear()
	_data = {}
	_set_running_ui(false)
	_status_label.text = "Rebuild cancelled. Existing manifest was not modified."
	_detail_label.text = ""


func _on_custom_action(action: StringName) -> void:
	if String(action) == "cancel":
		_cancel_rebuild()


func _on_close_requested() -> void:
	if _running:
		_cancel_rebuild()
	hide()


func _set_running_ui(running: bool) -> void:
	var ok_btn := get_ok_button()
	if is_instance_valid(ok_btn):
		ok_btn.disabled = running
	if is_instance_valid(_cancel_button):
		_cancel_button.visible = running


func _apply_dialog_size() -> void:
	var target := DIALOG_SIZE
	if Engine.is_editor_hint():
		var scale := EditorInterface.get_editor_scale()
		if not is_equal_approx(scale, 1.0):
			target = Vector2i(Vector2(target) * scale)
	var usable := DisplayServer.screen_get_usable_rect(current_screen)
	target.x = mini(target.x, maxi(360, usable.size.x - 32))
	target.y = mini(target.y, maxi(150, usable.size.y - 48))
	size = target
	_center_in_editor()


func _center_in_editor() -> void:
	var usable := DisplayServer.screen_get_usable_rect(current_screen)
	var anchor_rect := usable
	if Engine.is_editor_hint():
		var base := EditorInterface.get_base_control()
		if base != null and base.get_window() != null:
			var ed_win := base.get_window()
			anchor_rect = Rect2i(ed_win.position, ed_win.size)
	var centered := anchor_rect.position + (anchor_rect.size - size) / 2
	var max_x := usable.position.x + maxi(0, usable.size.x - size.x)
	var max_y := usable.position.y + maxi(0, usable.size.y - size.y)
	position = Vector2i(
		clampi(centered.x, usable.position.x, max_x),
		clampi(centered.y, usable.position.y, max_y)
	)
