# SPDX-FileCopyrightText: 2026 MediumEffort
# SPDX-License-Identifier: MPL-2.0
#
# This Source Code Form is subject to the terms of the Mozilla Public
# License, v. 2.0. If a copy of the MPL was not distributed with this
# file, You can obtain one at https://mozilla.org/MPL/2.0/.

@tool
extends AcceptDialog

## Notify-only update checker dialog for dsgd.
##
## Opens from Project > Tools > dsgd Tools... (DirectStorage) > Check for
## Updates... and never downloads or replaces addon files. Auto-checking on
## editor startup defaults to off and is controlled by the checkbox here.

const UPDATE_CHECKER_SCRIPT = preload("uid://bymj2q6myvs3")

@onready var _status_label: Label = %StatusLabel
@onready var _meta_label: Label = %MetaLabel
@onready var _notes_text: TextEdit = %NotesText
@onready var _auto_check_box: CheckBox = %AutoCheckBox

var _checker: Node = null
var _open_page_button: Button = null
var _skip_button: Button = null
var _check_again_button: Button = null
var _release_url: String = ""
var _latest_version: String = ""


func _ready() -> void:
	_checker = UPDATE_CHECKER_SCRIPT.new()
	add_child(_checker)
	_checker.check_completed.connect(_on_check_completed)

	_open_page_button = add_button("Open Page", false, "open_page")
	_skip_button = add_button("Skip This Version", false, "skip_version")
	_check_again_button = add_button("Check Again", false, "check_again")
	custom_action.connect(_on_custom_action)

	_auto_check_box.button_pressed = UPDATE_CHECKER_SCRIPT.is_auto_check_enabled()
	_auto_check_box.toggled.connect(_on_auto_check_toggled)
	close_requested.connect(hide)
	wrap_controls = false
	_set_action_visibility(false, false)


const COMPACT_SIZE := Vector2i(520, 170)
const NOTES_SIZE := Vector2i(520, 340)


func open() -> void:
	if not is_node_ready():
		await ready
	_auto_check_box.set_pressed_no_signal(UPDATE_CHECKER_SCRIPT.is_auto_check_enabled())
	_apply_dialog_size(false)
	show()
	call_deferred("_center_in_editor")
	_start_check()


func _start_check() -> void:
	_release_url = UPDATE_CHECKER_SCRIPT.ASSET_STORE_PAGE_URL
	_latest_version = ""
	var current: String = UPDATE_CHECKER_SCRIPT.get_current_version()
	_status_label.text = "Checking for updates..."
	_meta_label.text = "Installed: %s" % (_format_version(current) if not current.is_empty() else "unknown")
	_notes_text.text = ""
	_notes_text.visible = false
	_check_again_button.disabled = true
	_set_action_visibility(false, false)
	_checker.check_for_updates(true)


func _on_check_completed(result: Dictionary) -> void:
	_check_again_button.disabled = false
	var ok := bool(result.get("ok", false))
	var current := String(result.get("current_version", ""))
	var latest := String(result.get("latest_version", ""))
	var source := String(result.get("source", ""))
	var notes := String(result.get("notes", ""))
	_release_url = String(result.get("release_url", UPDATE_CHECKER_SCRIPT.ASSET_STORE_PAGE_URL))
	_latest_version = latest

	var store_status := _format_source_status(result.get("asset_store", {}))
	var gh_status := _format_source_status(result.get("github", {}))
	var sources_line := "Installed: %s | Asset Store: %s | GitHub: %s" % [_format_version(current), store_status, gh_status]

	if not ok:
		_status_label.text = "Could not check for updates."
		_meta_label.text = "%s\nError: %s" % [sources_line, String(result.get("error", "Unknown error"))]
		_notes_text.visible = false
		_set_action_visibility(true, false)
		return

	var source_label := "Godot Asset Store" if source == "asset_store" else "GitHub Releases"
	var update_available := bool(result.get("update_available", false))
	_meta_label.text = sources_line

	if update_available:
		var skipped: bool = UPDATE_CHECKER_SCRIPT.get_skipped_version() == UPDATE_CHECKER_SCRIPT.normalize_version(latest) and not latest.is_empty()
		_status_label.text = "Update available (%s): %s -> %s%s" % [source_label, _format_version(current), _format_version(latest), " (skipped)" if skipped else ""]
		_notes_text.text = notes
		_notes_text.visible = not notes.is_empty()
		_notes_text.scroll_vertical = 0
		_set_action_visibility(true, not skipped)
		_apply_dialog_size(not notes.is_empty())
	else:
		_status_label.text = "You are up to date (%s)." % _format_version(current)
		_notes_text.text = ""
		_notes_text.visible = false
		_set_action_visibility(true, false)
		_apply_dialog_size(false)


func _on_custom_action(action: StringName) -> void:
	match String(action):
		"open_page":
			if UPDATE_CHECKER_SCRIPT.is_allowed_release_url(_release_url):
				OS.shell_open(_release_url)
		"skip_version":
			if not _latest_version.is_empty():
				UPDATE_CHECKER_SCRIPT.set_skipped_version(_latest_version)
				_skip_button.visible = false
				_status_label.text += " (skipped)"
		"check_again":
			_start_check()


func _on_auto_check_toggled(pressed: bool) -> void:
	UPDATE_CHECKER_SCRIPT.set_auto_check_enabled(pressed)


func _apply_dialog_size(show_notes: bool) -> void:
	var target := NOTES_SIZE if show_notes else COMPACT_SIZE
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


func _set_action_visibility(show_open: bool, show_skip: bool) -> void:
	if is_instance_valid(_open_page_button):
		_open_page_button.visible = show_open
	if is_instance_valid(_skip_button):
		_skip_button.visible = show_skip


static func _format_source_status(res: Variant) -> String:
	if typeof(res) != TYPE_DICTIONARY:
		return "n/a"
	var d := res as Dictionary
	if bool(d.get("ok", false)):
		return _format_version(String(d.get("version", "")))
	return "unavailable"


static func _format_version(ver: String) -> String:
	return "unknown" if ver.is_empty() else "v" + ver
