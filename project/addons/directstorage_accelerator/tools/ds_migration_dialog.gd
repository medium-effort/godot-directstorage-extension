# SPDX-FileCopyrightText: 2026 MediumEffort
# SPDX-License-Identifier: MPL-2.0
#
# This Source Code Form is subject to the terms of the Mozilla Public
# License, v. 2.0. If a copy of the MPL was not distributed with this
# file, You can obtain one at https://mozilla.org/MPL/2.0/.

@tool
extends Window

## Front-end UI for the DirectStorage texture migration tool.
##
## Displays a folder-hierarchy Tree with checkboxes (matching Godot's export dialog
## UX), allowing users to filter by directory and select which textures to migrate
## or keep. Backs up original .import files into a ZIP archive, rewrites .import
## files, coordinates batch reimports, verifies artifacts, auto-deletes replaced
## .ctex cache, and provides one-click rollback.

const CORE = preload("res://addons/directstorage_accelerator/tools/ds_migration_core.gd")

const BATCH_SIZE := 50
const COL_ASSET := 0
const COL_SIZE := 1
const COL_ACTION := 2
## Hover must settle before the detail panel changes; fast mouse movement
## across the tree should not flash unrelated rows in the panel.
const DETAIL_HOVER_DELAY_SEC := 0.3
## Ignore tiny synthetic/twitch motion after an Action choice; real movement re-arms hover.
const HOVER_REARM_DISTANCE_PX := 4.0
## ConfirmationDialog modes: the dialog is shared by the restore confirmation and
## the "restart the editor" prompt that follows a committed restore.
const CONFIRM_RESTORE := "restore"
const CONFIRM_RESTART := "restart"
const CONFIRM_LOSSY_MIGRATE := "lossy_migrate"
const CONFIRM_AUTO_NORMAL := "auto_normal"
## Upper bound for letting the editor's own scan/import settle before restarting.
const RESTART_SETTLE_TIMEOUT_MS := 30000
## Cancel button of the restart prompt: declining the restart reimports in-session.
const RESTART_CANCEL_TEXT := "Reimport without restarting"
const AUTO_NORMAL_ACTION_SUFFIX := " (auto - verify)"
const REJECTED_NORMAL_ACTION_SUFFIX := " (check normal)"
const AUTO_NORMAL_CONFIRM_MAX_NAMES := 15
const ACTION_LABELS := [
	"Skip (Keep Texture2D)",
	"Migrate - VRAM Compressed",
	"Migrate - VRAM Uncompressed",
	"Migrate - Normal Map",
]
const ACTION_LABEL_KEEP_DS := "Keep DirectStorage Texture"
const ACTION_LABEL_REVERT_TEXTURE2D := "Revert to Texture2D"
const ACTION_LABEL_SWITCH_COMPRESSED := "Switch to VRAM Compressed"
const ACTION_LABEL_SWITCH_UNCOMPRESSED := "Switch to VRAM Uncompressed"

const PRESET_HINTS := [
	"Checks >= 16 MiB (safe for load()). Use Scene Prewarm + DSPreloader for 2x-3.5x speedups.",
	"Checks >= 512 KiB for DSPreloader batch prewarming; tiny UI/icon sprites stay .ctex.",
	"Checks every eligible texture. Best when prioritizing GDeflate disk compression and full textures.dspkg packing with DSPreloader.",
]

@onready var _background: Panel = $Background
@onready var _layout: VBoxContainer = $Layout

# Controls
@onready var _filter_edit: LineEdit = %FilterEdit
@onready var _status_filter_option: OptionButton = %StatusFilterOption
@onready var _preset_option: OptionButton = %PresetOption
@onready var _preset_hint_label: Label = %PresetHintLabel
@onready var _select_all_button: Button = %SelectAllButton
@onready var _deselect_all_button: Button = %DeselectAllButton
@onready var _expand_all_button: Button = %ExpandAllButton
@onready var _collapse_all_button: Button = %CollapseAllButton

@onready var _filter_banner: PanelContainer = %FilterBanner
@onready var _filter_info_label: Label = %FilterInfoLabel
@onready var _show_all_button: Button = %ShowAllButton

@onready var _content_split: VSplitContainer = %ContentSplit
@onready var _asset_tree: Tree = %AssetTree
@onready var _detail_header: PanelContainer = %DetailHeader
@onready var _detail_title: Label = %DetailTitle
@onready var _detail_body: RichTextLabel = %DetailBody
@onready var _summary_label: Label = %SummaryLabel
@onready var _coverage_label: Label = %CoverageLabel
@onready var _auto_delete_check: CheckBox = %AutoDeleteCheck

@onready var _progress_bar: ProgressBar = %ProgressBar
@onready var _log_label: RichTextLabel = %LogLabel

@onready var _scan_button: Button = %ScanButton
@onready var _restore_button: Button = %RestoreButton
@onready var _migrate_button: Button = %MigrateButton
@onready var _close_button: Button = %CloseButton

@onready var _restore_file_dialog: FileDialog = %RestoreFileDialog
@onready var _confirm_dialog: ConfirmationDialog = %ConfirmDialog

var _plan: Array[Dictionary] = []
var _embedded_containers: Array[String] = []
var _embedded_container_info: Array[Dictionary] = []
var _backup_sidecar_index: Dictionary = {}
var _file_items: Array[TreeItem] = []
var _preset_index := CORE.PRESET_DROP_IN
var _is_busy := false
var _pending_restore_zip := ""
## Which action the shared confirmation dialog is confirming (CONFIRM_*).
var _pending_action := CONFIRM_RESTORE
var _pending_migration_entries: Array[Dictionary] = []
## Sources the last restore put back on disk; reimported if the restart is skipped.
var _restored_sources: Array[String] = []
var _action_popup: PopupMenu
var _current_editing_item: TreeItem = null
var _last_closed_item: TreeItem = null
var _closed_by_toggle := false
var _popup_action_applied := false
var _is_scrolling := false
var _popup_just_closed_time: int = 0
var _popup_just_opened_time: int = 0
var _hover_candidate: TreeItem = null
var _hover_item: TreeItem = null
var _hover_elapsed := 0.0
## After choosing an Action menu item the pointer can still sit over a different
## row that was hidden behind the popup. Keep hover-to-select off until the mouse
## actually moves again.
var _hover_selection_blocked := false
var _hover_block_mouse_pos := Vector2.ZERO
var _suppress_item_selected := false


func _ready() -> void:
	_apply_editor_theme()

	close_requested.connect(_on_close_requested)
	_close_button.pressed.connect(hide)
	_scan_button.pressed.connect(_on_scan_pressed)
	_migrate_button.pressed.connect(_on_migrate_pressed)
	_restore_button.pressed.connect(_on_restore_pressed)

	_select_all_button.pressed.connect(_on_select_all_pressed)
	_deselect_all_button.pressed.connect(_on_deselect_all_pressed)
	_expand_all_button.pressed.connect(_on_expand_all_pressed)
	_collapse_all_button.pressed.connect(_on_collapse_all_pressed)
	_show_all_button.pressed.connect(_on_show_all_pressed)

	_filter_edit.text_changed.connect(_on_filter_changed)
	_status_filter_option.item_selected.connect(_on_status_filter_selected)
	_preset_option.item_selected.connect(_on_preset_selected)

	_asset_tree.item_edited.connect(_on_tree_item_edited)
	_asset_tree.item_selected.connect(_on_asset_item_selected)
	_asset_tree.custom_popup_edited.connect(_on_tree_custom_popup_edited)
	_asset_tree.gui_input.connect(_on_tree_gui_input)
	for child in _asset_tree.get_children(true):
		if child is ScrollBar:
			child.value_changed.connect(_on_tree_scrolled)

	_restore_file_dialog.file_selected.connect(_on_restore_file_selected)
	_confirm_dialog.confirmed.connect(_on_confirm_dialog_confirmed)
	_confirm_dialog.canceled.connect(_on_confirm_dialog_canceled)

	_setup_preset_options()
	_setup_tree_columns()
	_setup_status_options()
	_setup_action_popup()


func open() -> void:
	if not is_node_ready():
		await ready
	_on_scan_pressed()
	popup_centered()


func _on_close_requested() -> void:
	if not _is_busy:
		hide()


func _setup_tree_columns() -> void:
	_asset_tree.columns = 3
	_asset_tree.column_titles_visible = true
	_asset_tree.set_column_title(COL_ASSET, "Asset / Directory")
	_asset_tree.set_column_title(COL_SIZE, "Size")
	_asset_tree.set_column_title(COL_ACTION, "Action")
	_asset_tree.set_column_expand(COL_ASSET, true)
	_asset_tree.set_column_expand(COL_SIZE, false)
	_asset_tree.set_column_custom_minimum_width(COL_SIZE, 90)
	_asset_tree.set_column_expand(COL_ACTION, false)
	_asset_tree.set_column_custom_minimum_width(COL_ACTION, 270)


func _setup_status_options() -> void:
	_status_filter_option.clear()
	_status_filter_option.add_item("All Assets", 0)
	_status_filter_option.add_item("Eligible Only", 1)
	_status_filter_option.add_item("Adopt Only", 2)
	_status_filter_option.add_item("Upgrade Only", 3)
	_status_filter_option.add_item("Up to Date Only", 4)
	_status_filter_option.add_item("Skipped Only", 5)
	_status_filter_option.add_item("Auto-Detected Normal Maps Only", 6)
	_status_filter_option.add_item("Normal-Name Review Only", 7)


func _setup_preset_options() -> void:
	_preset_option.clear()
	_preset_option.add_item("Drop-in load() (No Code Changes)", CORE.PRESET_DROP_IN)
	_preset_option.add_item("Scene Prewarm (DSPreloader)", CORE.PRESET_SCENE_PREWARM)
	_preset_option.add_item("All Eligible", CORE.PRESET_ALL_ELIGIBLE)
	_preset_option.selected = CORE.PRESET_DROP_IN
	_preset_index = CORE.PRESET_DROP_IN
	_set_preset_hint(PRESET_HINTS[CORE.PRESET_DROP_IN])


func _set_preset_hint(hint: String) -> void:
	_preset_hint_label.text = hint
	_preset_hint_label.tooltip_text = hint
	_preset_option.tooltip_text = hint


func _detail_counts(item: TreeItem) -> Dictionary:
	if item == null:
		return {"total": 0, "checked": 0}
	var meta: Dictionary = item.get_metadata(0)
	if not meta.get("is_dir", false):
		var entry: Dictionary = meta.get("entry", {})
		if not bool(entry.get("eligible", false)):
			return {"total": 0, "checked": 0}
		return {"total": 1, "checked": 1 if item.is_checked(0) else 0}
	var total := 0
	var checked := 0
	var child := item.get_first_child()
	while child != null:
		var counts := _detail_counts(child)
		total += int(counts["total"])
		checked += int(counts["checked"])
		child = child.get_next()
	return {"total": total, "checked": checked}


func _on_asset_item_selected() -> void:
	if _suppress_item_selected:
		return
	# Tree.item_selected has no arguments in Godot 4.7; read the selection.
	var selected := _asset_tree.get_selected()
	_hover_item = selected
	_hover_candidate = selected
	_hover_elapsed = 0.0
	_update_detail_panel(selected)


func _process(delta: float) -> void:
	if not visible or not is_node_ready():
		return
	var pos := _asset_tree.get_local_mouse_position()
	var in_tree := Rect2(Vector2.ZERO, _asset_tree.size).has_point(pos)
	_update_hover_detail(_asset_tree.get_item_at_position(pos) if in_tree else null, delta)


func _update_hover_detail(item: TreeItem, delta: float) -> void:
	# After an Action popup choice, wait for real mouse movement before hovering
	# can select a row again.
	if _hover_selection_blocked:
		return
	# While the action popup is open the pointer is over the menu, not the row
	# the user is editing. Keep the details and selection on that row.
	if _action_popup != null and _action_popup.visible:
		return
	if item != _hover_candidate:
		_hover_candidate = item
		_hover_elapsed = 0.0
		return
	if item == null:
		return
	_hover_elapsed += delta
	if _hover_elapsed >= DETAIL_HOVER_DELAY_SEC and item != _hover_item:
		_hover_item = item
		_update_detail_panel(item)


## Hover-driven details should also move the tree cursor, but selecting an
## item that is already selected (or emitting item_selected back into the
## hover handler) would just reset the debounce for no visible change.
func _select_item_without_echo(item: TreeItem) -> void:
	if item == null or not item.is_selectable(0):
		return
	if _asset_tree.get_selected() == item:
		return
	_suppress_item_selected = true
	_asset_tree.set_selected(item, 0)
	_suppress_item_selected = false


func _update_detail_panel(item: TreeItem) -> void:
	if item == null:
		_detail_title.text = "No selection"
		_detail_body.text = "Select a texture or folder in the tree to see its migration details."
		return

	# Selection is part of the same update as the panel text. Doing it later in
	# the hover handler made the tree cursor visibly lag the detail text.
	_select_item_without_echo(item)

	var meta: Dictionary = item.get_metadata(0)
	if meta.get("is_dir", false):
		var path := str(meta.get("path", "res://"))
		var counts := _detail_counts(item)
		_detail_title.text = path.get_file() if path != "res://" else "res://"
		_detail_body.text = "Folder: %s\nEligible: %d\nSelected: %d" % [
			_escape_bbcode(path), int(counts["total"]), int(counts["checked"])
		]
		return

	var entry: Dictionary = meta.get("entry", {})
	var src := str(entry.get("source", ""))
	var bytes := int(entry.get("estimated_bytes", 0))
	var eligible := bool(entry.get("eligible", false))
	var mode := str(entry.get("mode", "skip"))
	var base_mode := str(entry.get("base_mode", mode))
	var reason := str(entry.get("detail_reason", entry.get("reason", "")))
	var lines: Array[String] = []
	if base_mode == "up_to_date" or mode == "up_to_date":
		lines.append("Status: Already using DirectStorage")
		if item.is_editable(COL_ACTION):
			lines.append("Action: %s" % _escape_bbcode(item.get_text(COL_ACTION)))
		if mode == "revert":
			lines.append("After action: Godot Texture2D importer")
		_append_format_detail(lines, entry)
	elif eligible:
		lines.append("Recommendation: %s" % _escape_bbcode(CORE.recommendation_note(bytes)))
		lines.append("Action: %s" % _escape_bbcode(item.get_text(COL_ACTION)))
		if not reason.is_empty():
			var format_desc := reason.split(" -> ")[0]
			lines.append("Current format: %s" % _escape_bbcode(format_desc))
		_append_format_detail(lines, entry)
		_append_normal_detection_detail(lines, entry, true)
		if CORE.is_lossy_lossless_entry(entry):
			lines.append(_warning_bbcode_line(_lossy_lossless_warning_text(entry)))
		if CORE.is_possible_detect_normal_map(entry):
			lines.append(_warning_bbcode_line(
				"Possible normal map: filename suggests normal data while the sidecar uses Detect; default lossy uses generic BC1. Choose Action > Migrate - Normal Map (BC5), Migrate - VRAM Uncompressed, or Skip."
			))
	else:
		lines.append("Status: Not eligible for migration")
		_append_format_detail(lines, entry)
		if not reason.is_empty():
			lines.append("Reason: %s" % _escape_bbcode(reason))
		_append_normal_detection_detail(lines, entry, false)
	lines.append("Path: %s" % _escape_bbcode(src))
	var uid := str(entry.get("uid", ""))
	if not uid.is_empty():
		lines.append("UID: %s" % _escape_bbcode(uid))

	_detail_title.text = src.get_file()
	_detail_body.text = "\n".join(PackedStringArray(lines))


func _normal_detection_evidence_text(entry: Dictionary) -> String:
	var evidence_raw: Variant = entry.get("normal_map_evidence", [])
	if not evidence_raw is Array:
		return ""
	var evidence_strings: Array[String] = []
	for ev in evidence_raw:
		evidence_strings.append(str(ev))
	return "; ".join(PackedStringArray(evidence_strings))


func _append_normal_detection_detail(lines: Array[String], entry: Dictionary, eligible: bool) -> void:
	if bool(entry.get("normal_map_inferred", false)):
		var confidence := str(entry.get("normal_map_confidence", "name_only"))
		var guidance := "Verify this is really a normal map; if it is a regular asset choose \"Migrate - VRAM Compressed\"."
		if not eligible:
			guidance = "Verify this is really a normal map before choosing Action > Migrate - Normal Map."
		lines.append(_warning_bbcode_line(
			"Normal map auto-detected (%s). %s" % [confidence, guidance]
		))
		var evidence_text := _normal_detection_evidence_text(entry)
		if not evidence_text.is_empty():
			lines.append("Evidence: %s" % _escape_bbcode(evidence_text))
	elif bool(entry.get("normal_map_rejected", false)):
		lines.append(_warning_bbcode_line(
			"Normal-map filename matched, but pixel analysis rejected normal-map content. Confirm manually; if this is really a normal map choose Action > Migrate - Normal Map."
		))


func _normal_detection_action_tooltip(entry: Dictionary, base_tooltip: String) -> String:
	if bool(entry.get("normal_map_inferred", false)):
		return "Auto-detected normal map (%s). Evidence: %s. %s" % [
			str(entry.get("normal_map_confidence", "name_only")),
			_normal_detection_evidence_text(entry),
			base_tooltip,
		]
	if bool(entry.get("normal_map_rejected", false)):
		return "Normal-map filename matched, but pixel analysis rejected normal-map content. Review manually; choose Migrate - Normal Map if it really is a normal map."
	return base_tooltip


func _mapped_is_layered(mapped: Dictionary) -> bool:
	return not mapped.has("compression/mode") and mapped.has("compress/mode")


func _mapped_compression_mode(mapped: Dictionary) -> String:
	if _mapped_is_layered(mapped):
		var mode := str(mapped.get("compress/mode", "0")).trim_prefix("\"").trim_suffix("\"").strip_edges()
		if mode == "2":
			return "0"
		if mode == "3":
			return "1"
		return mode
	return str(mapped.get("compression/mode", CORE.DS_DEFAULTS.get("compression/mode", "0"))).strip_edges()


func _mapped_is_normal_map(mapped: Dictionary) -> bool:
	return str(mapped.get("compress/normal_map", CORE.DS_DEFAULTS.get("compress/normal_map", "0"))).strip_edges() == "1"


func _mapped_is_high_quality(mapped: Dictionary) -> bool:
	return str(mapped.get("compression/high_quality", CORE.DS_DEFAULTS.get("compression/high_quality", "false"))).strip_edges().to_lower() == "true"


func _lossy_lossless_warning_text(entry: Dictionary) -> String:
	var mapped: Dictionary = entry.get("mapped_params", {})
	if _mapped_is_normal_map(mapped):
		var codec := "BC7" if _mapped_is_high_quality(mapped) else "BC5"
		return "Quality risk: Lossy VRAM Compressed (%s normal map). Normal data is block-compressed; verify visual quality before migrating. Use Action > Migrate - VRAM Uncompressed or Skip for lossless fidelity." % codec
	if _mapped_is_high_quality(mapped):
		return "Quality risk: Lossy VRAM Compressed (BPTC BC7). Smooth gradients, fine detail, and alpha sprites can visibly degrade; use Action > Migrate - Normal Map, Migrate - VRAM Uncompressed, or Skip for this row."
	return "Quality risk: Lossy VRAM Compressed (S3TC BC1/BC3). Normal maps, smooth gradients, fine detail, and alpha sprites can visibly degrade; use Action > Migrate - Normal Map, Migrate - VRAM Uncompressed, or Skip for this row."


func _append_format_detail(lines: Array[String], entry: Dictionary) -> void:
	var mapped: Dictionary = entry.get("mapped_params", {})
	if mapped.is_empty():
		return
	var layered := _mapped_is_layered(mapped)
	var mode := _mapped_compression_mode(mapped)
	var high_quality := _mapped_is_high_quality(mapped)
	var normal_map := _mapped_is_normal_map(mapped)
	var color_space := str(mapped.get("compression/color_space", CORE.DS_DEFAULTS.get("compression/color_space", "1"))).strip_edges()
	var format_desc := "VRAM Uncompressed" if mode == "1" else "VRAM Compressed"
	if mode != "1" and not layered:
		if high_quality:
			format_desc += " (BC7)"
		elif normal_map:
			format_desc += " (BC5)"
		else:
			format_desc += " (S3TC)"
	lines.append("DirectStorage format: %s" % format_desc)
	if layered:
		return
	lines.append("Normal map: %s" % ("Enabled" if normal_map else "Disabled"))
	lines.append("Color space: %s" % ("Linear" if color_space == "0" else "sRGB"))


func _escape_bbcode(text: String) -> String:
	return text.replace("[", "[lb]")


func _warning_bbcode_line(text: String) -> String:
	return "[color=yellow]⚠ %s[/color]" % _escape_bbcode(text)


func _on_preset_selected(idx: int) -> void:
	_preset_index = idx
	if idx >= 0 and idx < PRESET_HINTS.size():
		_set_preset_hint(PRESET_HINTS[idx])
	_apply_preset_selection()


func _apply_preset_selection() -> void:
	for item in _file_items:
		var meta: Dictionary = item.get_metadata(0)
		if meta.get("is_dir", false):
			continue
		var entry: Dictionary = meta.get("entry", {})
		var eligible := bool(entry.get("eligible", false))
		var checked := eligible and CORE.should_auto_check(int(entry.get("estimated_bytes", 0)), _preset_index)
		item.set_checked(0, checked)
		item.set_indeterminate(0, false)
	_update_folder_check_states(_asset_tree.get_root())
	_update_summary_and_actions()


# ==============================================================================
# Editor Theme Integration
# ==============================================================================

func _apply_editor_theme() -> void:
	if not Engine.is_editor_hint():
		return
	_apply_editor_theme_look()
	var scale := EditorInterface.get_editor_scale()
	if is_equal_approx(scale, 1.0):
		return
	content_scale_factor = scale
	min_size = Vector2i(Vector2(min_size) * scale)
	size = Vector2i(Vector2(size) * scale)


func _apply_editor_theme_look() -> void:
	var editor_theme: Theme = EditorInterface.get_editor_theme()
	theme = editor_theme
	_layout.theme = editor_theme
	_restore_file_dialog.theme = editor_theme
	_confirm_dialog.theme = editor_theme
	if _action_popup != null:
		_action_popup.theme = editor_theme

	var dialog_style: StyleBox = editor_theme.get_stylebox("panel", "AcceptDialog")
	if dialog_style != null:
		_background.add_theme_stylebox_override("panel", dialog_style)
		_layout.offset_left = dialog_style.get_margin(SIDE_LEFT)
		_layout.offset_top = dialog_style.get_margin(SIDE_TOP)
		_layout.offset_right = -dialog_style.get_margin(SIDE_RIGHT)
		_layout.offset_bottom = -dialog_style.get_margin(SIDE_BOTTOM)

	var header_style: StyleBox = editor_theme.get_stylebox("title_button_normal", "Tree")
	if header_style != null:
		_detail_header.add_theme_stylebox_override("panel", header_style)


func _strip_editor_theme() -> void:
	theme = null
	_layout.theme = null
	_restore_file_dialog.theme = null
	_confirm_dialog.theme = null
	if _action_popup != null:
		_action_popup.theme = null
	_background.remove_theme_stylebox_override("panel")
	_detail_header.remove_theme_stylebox_override("panel")


func _notification(what: int) -> void:
	if not Engine.is_editor_hint() or not is_node_ready():
		return
	if what == NOTIFICATION_EDITOR_PRE_SAVE:
		_strip_editor_theme()
	elif what == NOTIFICATION_EDITOR_POST_SAVE:
		_apply_editor_theme_look()


# ==============================================================================
# Scanning & Tree Building
# ==============================================================================

func _on_scan_pressed() -> void:
	if _is_busy:
		return
	_log("Scanning project for textures...")
	_plan = CORE.scan()
	_embedded_container_info = CORE.inspect_embedded_texture_containers()
	_embedded_containers.clear()
	for container_info in _embedded_container_info:
		_embedded_containers.append(str(container_info.get("source", "")))
	_backup_sidecar_index = CORE.build_backup_sidecar_index()
	_rebuild_tree()
	_log("Scan finished. Discovered %d textures." % _plan.size())
	if not _embedded_containers.is_empty():
		var embedded_images := 0
		var embedded_normals := 0
		for container_info in _embedded_container_info:
			embedded_images += int(container_info.get("embedded_image_count", 0))
			embedded_normals += int(container_info.get("embedded_normal_texture_count", 0))
		var embedded_detail := " (%d embedded image(s)" % embedded_images
		if embedded_normals > 0:
			embedded_detail += ", %d normal-map texture reference(s)" % embedded_normals
		embedded_detail += ")"
		_log("Embedded textures in %d .gltf/.glb container(s)%s are outside this tool's scope (listed in the coverage report)." % [_embedded_containers.size(), embedded_detail])
	var auto_normal_count := 0
	var rejected_normal_count := 0
	for entry in _plan:
		if bool(entry.get("normal_map_inferred", false)):
			auto_normal_count += 1
		elif bool(entry.get("normal_map_rejected", false)):
			rejected_normal_count += 1
	if auto_normal_count > 0:
		_log("[WARN] %d texture(s) auto-detected as normal maps; review them before migrating." % auto_normal_count)
	if rejected_normal_count > 0:
		_log("[WARN] %d normal-like filename(s) were rejected by pixel analysis; review them manually before migrating." % rejected_normal_count)


func _get_folder_icon() -> Texture2D:
	if Engine.is_editor_hint() and EditorInterface.get_base_control() != null:
		var theme := EditorInterface.get_editor_theme()
		if theme.has_icon("Folder", "EditorIcons"):
			return theme.get_icon("Folder", "EditorIcons")
	return null


func _get_file_icon(ext: String) -> Texture2D:
	if Engine.is_editor_hint() and EditorInterface.get_base_control() != null:
		var theme := EditorInterface.get_editor_theme()
		if theme.has_icon("ImageTexture", "EditorIcons"):
			return theme.get_icon("ImageTexture", "EditorIcons")
		elif theme.has_icon("File", "EditorIcons"):
			return theme.get_icon("File", "EditorIcons")
	return null


func _rebuild_tree() -> void:
	_asset_tree.clear()
	_file_items.clear()

	var root_item := _asset_tree.create_item()
	root_item.set_cell_mode(0, TreeItem.CELL_MODE_CHECK)
	root_item.set_text(0, "res://")
	root_item.set_icon(0, _get_folder_icon())
	root_item.set_editable(0, true)
	root_item.set_metadata(0, {"is_dir": true, "path": "res://"})

	var dir_items: Dictionary = {"res://": root_item}
	var folder_icon := _get_folder_icon()

	for entry in _plan:
		var src_res: String = entry.get("source", "")
		var clean_path := src_res.trim_prefix("res://").trim_prefix("/")
		var parts := clean_path.split("/")
		var current_path := "res://"
		var parent_item := root_item

		# Create folder hierarchy
		for i in range(parts.size() - 1):
			var dir_name := parts[i]
			current_path = current_path.path_join(dir_name)
			if not dir_items.has(current_path):
				var dir_item := _asset_tree.create_item(parent_item)
				dir_item.set_cell_mode(0, TreeItem.CELL_MODE_CHECK)
				dir_item.set_text(0, dir_name + "/")
				dir_item.set_icon(0, folder_icon)
				dir_item.set_editable(0, true)
				dir_item.set_metadata(0, {"is_dir": true, "path": current_path})
				dir_items[current_path] = dir_item
			parent_item = dir_items[current_path]

		# Create file item
		var file_name := parts[parts.size() - 1]
		var file_item := _asset_tree.create_item(parent_item)
		file_item.set_cell_mode(COL_ASSET, TreeItem.CELL_MODE_CHECK)
		var est_bytes := int(entry.get("estimated_bytes", 0))
		var eligible: bool = entry.get("eligible", false)
		file_item.set_text(COL_ASSET, file_name)
		file_item.set_icon(COL_ASSET, _get_file_icon(file_name.get_extension()))
		if eligible:
			file_item.set_tooltip_text(COL_ASSET, "%s\n%s" % [src_res, CORE.recommendation_note(est_bytes)])
		else:
			file_item.set_tooltip_text(COL_ASSET, src_res)
		file_item.set_metadata(COL_ASSET, {"is_dir": false, "entry": entry})
		_file_items.append(file_item)

		file_item.set_cell_mode(COL_SIZE, TreeItem.CELL_MODE_STRING)
		file_item.set_editable(COL_SIZE, false)
		file_item.set_text_alignment(COL_SIZE, HORIZONTAL_ALIGNMENT_RIGHT)
		file_item.set_text(COL_SIZE, CORE._format_bytes(est_bytes) if est_bytes > 0 or eligible else "")

		var mode: String = entry.get("mode", "skip")
		var reason: String = entry.get("reason", "")
		var iver: int = entry.get("importer_version", 0)

		if mode == "up_to_date" and str(entry.get("importer", "")) == CORE.LAYERED_IMPORTER:
			file_item.set_cell_mode(COL_ACTION, TreeItem.CELL_MODE_STRING)
			file_item.set_text(COL_ACTION, "Up to date (DirectStorage Texture2DArray)")
			file_item.set_editable(COL_ACTION, false)
			file_item.set_checked(COL_ASSET, false)
			file_item.set_editable(COL_ASSET, false)
			file_item.set_selectable(COL_ASSET, true)
		elif mode == "up_to_date":
			if not entry.has("_up_to_date_mapped_params"):
				entry["_up_to_date_mapped_params"] = (entry.get("mapped_params", {}) as Dictionary).duplicate(true)
			file_item.set_cell_mode(COL_ACTION, TreeItem.CELL_MODE_CUSTOM)
			file_item.set_custom_as_button(COL_ACTION, true)
			file_item.set_text(COL_ACTION, ACTION_LABEL_KEEP_DS)
			file_item.set_editable(COL_ACTION, true)
			file_item.set_tooltip_text(COL_ACTION, "Click to choose action")
			file_item.set_checked(COL_ASSET, false)
			file_item.set_editable(COL_ASSET, false)
			file_item.set_selectable(COL_ASSET, true)
		else:
			# Interactive Custom Dropdown Button (CELL_MODE_CUSTOM)
			file_item.set_cell_mode(COL_ACTION, TreeItem.CELL_MODE_CUSTOM)
			file_item.set_custom_as_button(COL_ACTION, true)
			file_item.set_editable(COL_ACTION, true)
			file_item.set_tooltip_text(COL_ACTION, "Click to choose migration action")

			var action_idx := 0
			if eligible:
				var mapped_params: Dictionary = entry.get("mapped_params", {})
				action_idx = CORE.action_for_params(mapped_params)

				var action_label: String = ACTION_LABELS[action_idx]
				if action_idx == CORE.ACTION_NORMAL_MAP and bool(entry.get("normal_map_inferred", false)):
					action_label += AUTO_NORMAL_ACTION_SUFFIX
				elif bool(entry.get("normal_map_rejected", false)):
					action_label += REJECTED_NORMAL_ACTION_SUFFIX
				file_item.set_text(COL_ACTION, action_label)
				file_item.set_tooltip_text(COL_ACTION, _normal_detection_action_tooltip(entry, "Click to choose migration action."))
				file_item.set_checked(COL_ASSET, CORE.should_auto_check(est_bytes, _preset_index))
				file_item.set_editable(COL_ASSET, true)
				file_item.set_selectable(COL_ASSET, true)
			else:
				action_idx = 0 # Skip
				var skip_label: String = ACTION_LABELS[action_idx]
				if bool(entry.get("normal_map_inferred", false)):
					skip_label += AUTO_NORMAL_ACTION_SUFFIX
				elif bool(entry.get("normal_map_rejected", false)):
					skip_label += REJECTED_NORMAL_ACTION_SUFFIX
				file_item.set_text(COL_ACTION, skip_label)
				file_item.set_tooltip_text(COL_ACTION, _normal_detection_action_tooltip(entry, "Click to choose migration action."))
				file_item.set_checked(COL_ASSET, false)
				file_item.set_editable(COL_ASSET, false)
				file_item.set_selectable(COL_ASSET, true)
				var disabled_color := Color(1, 1, 1, 0.4)
				file_item.set_custom_color(COL_ASSET, disabled_color)
				file_item.set_custom_color(COL_SIZE, disabled_color)

	_update_folder_check_states(root_item)
	_apply_filters()
	_update_summary_and_actions()


# ==============================================================================
# Filtering & Search
# ==============================================================================

func _on_filter_changed(_new_text: String) -> void:
	_apply_filters()


func _on_status_filter_selected(_idx: int) -> void:
	_apply_filters()


func _on_show_all_pressed() -> void:
	_filter_edit.text = ""
	_status_filter_option.selected = 0
	_apply_filters()


func _apply_filters() -> void:
	var query := _filter_edit.text.strip_edges().to_lower()
	var status_filter_id := _status_filter_option.get_selected_id()

	var visible_count := 0
	var total := _file_items.size()

	for file_item in _file_items:
		var meta: Dictionary = file_item.get_metadata(0)
		var entry: Dictionary = meta.get("entry", {})
		var src_path := str(entry.get("source", "")).to_lower()
		var file_name := src_path.get_file()
		var mode: String = entry.get("mode", "skip")
		var eligible: bool = entry.get("eligible", false)

		var text_match := query.is_empty() or src_path.contains(query) or file_name.contains(query)
		var status_match := true

		match status_filter_id:
			1: # Eligible Only
				status_match = eligible
			2: # Adopt Only
				status_match = (mode == "adopt")
			3: # Upgrade Only
				status_match = (mode == "upgrade")
			4: # Up to date Only
				status_match = (mode == "up_to_date")
			5: # Skipped Only
				status_match = (mode == "skip")
			6: # Auto-Detected Normal Maps Only
				status_match = bool(entry.get("normal_map_inferred", false))
			7: # Normal-Name Review Only
				status_match = bool(entry.get("normal_map_rejected", false))

		var visible := text_match and status_match
		file_item.visible = visible
		if visible:
			visible_count += 1

	# Recursively propagate visibility to directories
	_propagate_dir_visibility(_asset_tree.get_root())

	# Update subtle filter banner
	var hidden_count := total - visible_count
	if hidden_count > 0:
		_filter_banner.visible = true
		_filter_info_label.text = "Showing %d of %d textures (%d hidden by current filter)." % [visible_count, total, hidden_count]
	else:
		_filter_banner.visible = false


func _propagate_dir_visibility(item: TreeItem) -> bool:
	if item == null:
		return false
	var meta: Dictionary = item.get_metadata(0)
	if not meta.get("is_dir", false):
		return item.visible

	var any_child_visible := false
	var child := item.get_first_child()
	while child != null:
		if _propagate_dir_visibility(child):
			any_child_visible = true
		child = child.get_next()

	item.visible = any_child_visible
	return any_child_visible


# ==============================================================================
# Selection & Tree Interactions
# ==============================================================================

func _setup_action_popup() -> void:
	_action_popup = PopupMenu.new()
	_action_popup.name = "ActionPopupMenu"
	_action_popup.id_pressed.connect(_on_action_popup_id_pressed)
	_action_popup.popup_hide.connect(_on_action_popup_hide)
	add_child(_action_popup)


func _populate_action_popup(entry: Dictionary) -> void:
	if _action_popup == null:
		return
	_action_popup.clear()
	var base_mode := str(entry.get("base_mode", entry.get("mode", "skip")))
	if base_mode == "up_to_date":
		_action_popup.add_item(ACTION_LABEL_KEEP_DS, CORE.ACTION_KEEP_DIRECTSTORAGE)
		var mapped: Dictionary = entry.get("mapped_params", {})
		if _mapped_compression_mode(mapped) == "1":
			_action_popup.add_item(ACTION_LABEL_SWITCH_COMPRESSED, CORE.ACTION_VRAM_COMPRESSED)
		else:
			_action_popup.add_item(ACTION_LABEL_SWITCH_UNCOMPRESSED, CORE.ACTION_VRAM_UNCOMPRESSED)
		var backup_info := _revert_backup_info_for_entry(entry)
		if backup_info.is_empty():
			_action_popup.add_item(ACTION_LABEL_REVERT_TEXTURE2D + " (no original backup)", CORE.ACTION_REVERT_TEXTURE2D)
			_action_popup.set_item_disabled(_action_popup.get_item_count() - 1, true)
		else:
			_action_popup.add_item(ACTION_LABEL_REVERT_TEXTURE2D, CORE.ACTION_REVERT_TEXTURE2D)
		return
	for i in range(ACTION_LABELS.size()):
		_action_popup.add_item(ACTION_LABELS[i], i)


func _revert_backup_info_for_entry(entry: Dictionary) -> Dictionary:
	var base_mode := str(entry.get("base_mode", entry.get("mode", "skip")))
	if base_mode != "up_to_date":
		return {}
	var src := str(entry.get("source", ""))
	var info: Dictionary = _backup_sidecar_index.get(src, {})
	if info.is_empty():
		return {}
	var entry_uid := str(entry.get("uid", ""))
	var backup_uid := str(info.get("uid", ""))
	if not entry_uid.is_empty() and not backup_uid.is_empty() and entry_uid != backup_uid:
		return {}
	return info


func _on_tree_gui_input(event: InputEvent) -> void:
	if event is InputEventMouseMotion:
		if _hover_selection_blocked:
			if _action_popup != null and _action_popup.visible:
				return
			var mouse_moved := Vector2(DisplayServer.mouse_get_position()).distance_to(_hover_block_mouse_pos) >= HOVER_REARM_DISTANCE_PX
			if mouse_moved:
				_hover_selection_blocked = false
				_hover_candidate = null
				_hover_elapsed = 0.0
		return
	if not (event is InputEventMouseButton):
		return
	var mb := event as InputEventMouseButton

	# Mouse wheel -> Hide popup when scrolling
	if mb.button_index in [MOUSE_BUTTON_WHEEL_UP, MOUSE_BUTTON_WHEEL_DOWN, MOUSE_BUTTON_WHEEL_LEFT, MOUSE_BUTTON_WHEEL_RIGHT] and mb.is_pressed():
		if _action_popup != null and _action_popup.visible:
			_is_scrolling = true
			_action_popup.hide()
		return

	# Left mouse button click directly on action cell
	if mb.button_index == MOUSE_BUTTON_LEFT and mb.is_pressed():
		var m_pos := mb.position
		var clicked_item := _asset_tree.get_item_at_position(m_pos)
		var clicked_col := _asset_tree.get_column_at_position(m_pos)

		if clicked_item != null and clicked_col == COL_ACTION:
			var meta: Dictionary = clicked_item.get_metadata(0)
			if not meta.get("is_dir", false):
				_asset_tree.accept_event()
				_toggle_or_open_popup_for_item(clicked_item)


func _on_tree_custom_popup_edited(_arrow_clicked: bool) -> void:
	var item := _asset_tree.get_edited()
	if item != null and _asset_tree.get_edited_column() == COL_ACTION:
		var meta: Dictionary = item.get_metadata(0)
		if not meta.get("is_dir", false):
			_toggle_or_open_popup_for_item(item)


func _on_tree_scrolled(_val: float) -> void:
	if _action_popup != null and _action_popup.visible:
		_is_scrolling = true
		_action_popup.hide()


func _toggle_or_open_popup_for_item(item: TreeItem) -> void:
	if item == null:
		return
	var meta: Dictionary = item.get_metadata(0)
	if meta.get("is_dir", false):
		return
	if not item.is_editable(COL_ACTION):
		return

	# 1. If popup is currently visible:
	if _action_popup != null and _action_popup.visible:
		if _current_editing_item == item:
			# Clicked SAME button that is already open -> TOGGLE CLOSE!
			_closed_by_toggle = true
			_last_closed_item = item
			_current_editing_item = null
			_popup_just_closed_time = Time.get_ticks_msec()
			_action_popup.hide()
			return
		else:
			# Clicked DIFFERENT button -> QUICK SWITCH!
			_action_popup.hide()
			_open_action_popup_for_item(item)
			return

	# 2. If popup is NOT currently visible:
	var now := Time.get_ticks_msec()
	# Debounce if it was just closed by clicking this same item (prevent duplicate event on same click)
	if (_current_editing_item == item or _last_closed_item == item) and (now - _popup_just_closed_time < 80):
		return

	# Open fresh popup for this item
	_open_action_popup_for_item(item)


func _open_action_popup_for_item(item: TreeItem) -> void:
	if item == null:
		return
	var meta: Dictionary = item.get_metadata(0)
	if meta.get("is_dir", false):
		return

	# Visually select the item row in the tree
	item.select(0)

	var entry: Dictionary = meta.get("entry", {})
	_populate_action_popup(entry)

	_current_editing_item = item
	_last_closed_item = null
	_closed_by_toggle = false
	_popup_action_applied = false
	_popup_just_opened_time = Time.get_ticks_msec()

	# Position popup right below the cell relative to Window parent
	var cell_rect := _asset_tree.get_item_area_rect(item, COL_ACTION)
	var local_pos := Vector2i(_asset_tree.global_position) + Vector2i(int(cell_rect.position.x), int(cell_rect.position.y + cell_rect.size.y))
	var popup_size := Vector2i(int(cell_rect.size.x), 0)

	_action_popup.popup_on_parent(Rect2i(local_pos, popup_size))


func _on_action_popup_hide() -> void:
	_popup_just_closed_time = Time.get_ticks_msec()
	if _current_editing_item != null:
		_last_closed_item = _current_editing_item
	_deferred_check_quick_switch.call_deferred()


func _deferred_check_quick_switch() -> void:
	if _closed_by_toggle:
		_closed_by_toggle = false
		_current_editing_item = null
		return

	if _popup_action_applied:
		_popup_action_applied = false
		_current_editing_item = null
		return

	if _is_scrolling:
		_is_scrolling = false
		_current_editing_item = null
		return

	var closing_item := _current_editing_item if _current_editing_item != null else _last_closed_item
	_current_editing_item = null

	# If mouse is inside the popup menu area, this was a click on the popup, not an underlying tree item
	if _action_popup != null:
		var popup_rect := Rect2(_action_popup.position, _action_popup.size)
		var win_mouse_pos := get_viewport().get_mouse_position()
		if popup_rect.has_point(win_mouse_pos):
			return

	var m_pos := _asset_tree.get_local_mouse_position()
	var clicked_item := _asset_tree.get_item_at_position(m_pos)
	var clicked_col := _asset_tree.get_column_at_position(m_pos)

	if clicked_item != null and clicked_col == COL_ACTION and clicked_item != closing_item:
		var meta: Dictionary = clicked_item.get_metadata(0)
		if not meta.get("is_dir", false):
			_open_action_popup_for_item(clicked_item)


func _on_action_popup_id_pressed(action_idx: int) -> void:
	if _current_editing_item == null and _last_closed_item == null:
		return
	_popup_action_applied = true
	_hover_selection_blocked = true
	_hover_block_mouse_pos = Vector2(DisplayServer.mouse_get_position())
	_hover_candidate = null
	_hover_elapsed = 0.0
	var target_item := _current_editing_item if _current_editing_item != null else _last_closed_item
	_current_editing_item = null
	_last_closed_item = null

	var meta: Dictionary = target_item.get_metadata(0)
	var entry: Dictionary = meta.get("entry", {})
	_handle_action_selected(target_item, entry, action_idx)
	_update_folder_check_states(_asset_tree.get_root())
	_update_summary_and_actions()


func _on_tree_item_edited() -> void:
	var item := _asset_tree.get_edited()
	if item == null:
		return
	var col := _asset_tree.get_edited_column()
	var meta: Dictionary = item.get_metadata(0)

	if col == 0:
		# Checkbox toggled
		if meta.get("is_dir", false):
			var want_checked := item.is_checked(0)
			_set_dir_checked_recursive(item, want_checked)
		else:
			var entry: Dictionary = meta.get("entry", {})
			if not bool(entry.get("eligible", false)) and item.is_checked(0):
				item.set_checked(0, false)
		_update_folder_check_states(_asset_tree.get_root())
		_set_preset_hint("Custom selection (modified manually). Re-select a preset to reset.")
		_update_summary_and_actions()

	elif col == COL_ACTION:
		# Action cell clicked!
		if not meta.get("is_dir", false):
			_toggle_or_open_popup_for_item(item)


func _remember_up_to_date_params(entry: Dictionary) -> void:
	if not entry.has("_up_to_date_mapped_params"):
		entry["_up_to_date_mapped_params"] = (entry.get("mapped_params", {}) as Dictionary).duplicate(true)


func _reset_up_to_date_action(item: TreeItem, entry: Dictionary) -> void:
	var orig: Dictionary = entry.get("_up_to_date_mapped_params", {})
	if not orig.is_empty():
		entry["mapped_params"] = orig.duplicate(true)
	entry["eligible"] = false
	entry["mode"] = "up_to_date"
	entry["base_mode"] = "up_to_date"
	entry["reason_category"] = "up_to_date"
	entry.erase("detail_reason")
	entry.erase("revert_zip_path")
	entry.erase("revert_zip_entry")
	entry.erase("revert_source_sha256")
	entry.erase("target_importer")
	entry.erase("expected_version")
	item.set_text(COL_ACTION, ACTION_LABEL_KEEP_DS)
	item.set_checked(0, false)
	item.set_editable(0, false)
	item.clear_custom_color(COL_ASSET)
	item.clear_custom_color(COL_SIZE)


func _handle_action_selected(item: TreeItem, entry: Dictionary, action_idx: int) -> void:
	var base_mode := str(entry.get("base_mode", entry.get("mode", "skip")))
	if action_idx == CORE.ACTION_KEEP_DIRECTSTORAGE:
		if base_mode == "up_to_date":
			_reset_up_to_date_action(item, entry)
		return
	if action_idx == CORE.ACTION_REVERT_TEXTURE2D:
		if base_mode != "up_to_date":
			return
		var backup_info := _revert_backup_info_for_entry(entry)
		if backup_info.is_empty():
			return
		_remember_up_to_date_params(entry)
		var orig: Dictionary = entry.get("_up_to_date_mapped_params", {})
		if not orig.is_empty():
			entry["mapped_params"] = orig.duplicate(true)
		entry["eligible"] = true
		entry["mode"] = "revert"
		entry["reason_category"] = "eligible"
		entry["revert_zip_path"] = str(backup_info.get("zip_res_path", ""))
		entry["revert_zip_entry"] = str(backup_info.get("zip_entry", ""))
		entry["revert_source_sha256"] = str(backup_info.get("source_sha256", ""))
		entry["target_importer"] = str(backup_info.get("importer", "texture"))
		entry["expected_version"] = int(backup_info.get("importer_version", 0))
		item.set_text(COL_ACTION, ACTION_LABEL_REVERT_TEXTURE2D)
		item.set_checked(0, true)
		item.set_editable(0, true)
		item.clear_custom_color(COL_ASSET)
		item.clear_custom_color(COL_SIZE)
		return
	if base_mode == "up_to_date":
		if action_idx != CORE.ACTION_VRAM_COMPRESSED and action_idx != CORE.ACTION_VRAM_UNCOMPRESSED:
			return
		_remember_up_to_date_params(entry)
		var orig: Dictionary = entry.get("_up_to_date_mapped_params", {})
		var target_mode := "0" if action_idx == CORE.ACTION_VRAM_COMPRESSED else "1"
		if _mapped_compression_mode(orig) == target_mode:
			_reset_up_to_date_action(item, entry)
			return
		var mapped: Dictionary = orig.duplicate(true) if not orig.is_empty() else (entry.get("mapped_params", {}) as Dictionary).duplicate(true)
		mapped["compression/mode"] = target_mode
		mapped["compression/high_quality"] = "false"
		entry["eligible"] = true
		entry["mode"] = "upgrade"
		entry["reason_category"] = "eligible"
		entry["mapped_params"] = mapped
		entry["base_mode"] = "up_to_date"
		item.set_text(COL_ACTION, ACTION_LABEL_SWITCH_COMPRESSED if target_mode == "0" else ACTION_LABEL_SWITCH_UNCOMPRESSED)
		item.set_checked(0, true)
		item.set_editable(0, true)
		item.clear_custom_color(COL_ASSET)
		item.clear_custom_color(COL_SIZE)
		return
	if action_idx < 0 or action_idx >= ACTION_LABELS.size():
		return
	item.set_text(COL_ACTION, ACTION_LABELS[action_idx])
	# An explicit user action confirms the row, so the auto-normal/review warnings no longer apply.
	entry["normal_map_inferred"] = false
	entry["normal_map_rejected"] = false
	item.set_tooltip_text(COL_ACTION, "Click to choose migration action")
	match action_idx:
		CORE.ACTION_SKIP: # Skip (Keep Texture2D)
			entry["eligible"] = false
			entry["mode"] = "skip"
			entry["reason_category"] = "skipped_by_user"
			item.set_checked(0, false)
			item.set_editable(0, false)
			entry["detail_reason"] = "Skipped by user (kept on default texture importer)"
			var disabled_color := Color(1, 1, 1, 0.4)
			item.set_custom_color(COL_ASSET, disabled_color)
			item.set_custom_color(COL_SIZE, disabled_color)

		CORE.ACTION_VRAM_COMPRESSED: # Migrate: VRAM Compressed
			entry["eligible"] = true
			entry["mode"] = CORE.action_mode_for_entry(entry, CORE.ACTION_VRAM_COMPRESSED)
			entry["reason_category"] = "eligible"
			entry["mapped_params"] = CORE.action_mapped_params(CORE.ACTION_VRAM_COMPRESSED)
			item.set_checked(0, true)
			item.set_editable(0, true)
			entry["detail_reason"] = "VRAM Compressed (BC/S3TC) -> compression/mode=0"
			item.clear_custom_color(COL_ASSET)
			item.clear_custom_color(COL_SIZE)

		CORE.ACTION_VRAM_UNCOMPRESSED: # Migrate: VRAM Uncompressed
			entry["eligible"] = true
			entry["mode"] = CORE.action_mode_for_entry(entry, CORE.ACTION_VRAM_UNCOMPRESSED)
			entry["reason_category"] = "eligible"
			entry["mapped_params"] = CORE.action_mapped_params(CORE.ACTION_VRAM_UNCOMPRESSED)
			item.set_checked(0, true)
			item.set_editable(0, true)
			entry["detail_reason"] = "VRAM Uncompressed -> compression/mode=1"
			item.clear_custom_color(COL_ASSET)
			item.clear_custom_color(COL_SIZE)

		CORE.ACTION_NORMAL_MAP: # Migrate: Normal Map
			entry["eligible"] = true
			entry["mode"] = CORE.action_mode_for_entry(entry, CORE.ACTION_NORMAL_MAP)
			entry["reason_category"] = "eligible"
			entry["mapped_params"] = CORE.action_mapped_params(
				CORE.ACTION_NORMAL_MAP,
				entry.get("mapped_params", {})
			)
			item.set_checked(0, true)
			item.set_editable(0, true)
			entry["detail_reason"] = "Normal Map -> compress/normal_map=1, compression/color_space=0"
			item.clear_custom_color(COL_ASSET)
			item.clear_custom_color(COL_SIZE)


func _set_dir_checked_recursive(item: TreeItem, checked: bool) -> void:
	if item == null:
		return
	var meta: Dictionary = item.get_metadata(0)
	if not meta.get("is_dir", false):
		var entry: Dictionary = meta.get("entry", {})
		if bool(entry.get("eligible", false)):
			item.set_checked(0, checked)
			item.set_indeterminate(0, false)
		else:
			item.set_checked(0, false)
			item.set_indeterminate(0, false)
	else:
		item.set_indeterminate(0, false)
		item.set_checked(0, checked)
		var child := item.get_first_child()
		while child != null:
			_set_dir_checked_recursive(child, checked)
			child = child.get_next()


func _update_folder_check_states(item: TreeItem) -> Dictionary:
	if item == null:
		return {"total": 0, "checked": 0}

	var meta: Dictionary = item.get_metadata(0)
	if not meta.get("is_dir", false):
		var entry: Dictionary = meta.get("entry", {})
		if not bool(entry.get("eligible", false)):
			return {"total": 0, "checked": 0}
		return {"total": 1, "checked": 1 if item.is_checked(0) else 0}

	var total_eligible := 0
	var checked_eligible := 0
	var child := item.get_first_child()
	while child != null:
		var res := _update_folder_check_states(child)
		total_eligible += res["total"]
		checked_eligible += res["checked"]
		child = child.get_next()

	if total_eligible == 0:
		item.set_checked(0, false)
		item.set_indeterminate(0, false)
	elif checked_eligible == 0:
		item.set_checked(0, false)
		item.set_indeterminate(0, false)
	elif checked_eligible == total_eligible:
		item.set_checked(0, true)
		item.set_indeterminate(0, false)
	else:
		item.set_checked(0, false)
		item.set_indeterminate(0, true)

	return {"total": total_eligible, "checked": checked_eligible}


func _on_select_all_pressed() -> void:
	for item in _file_items:
		var meta: Dictionary = item.get_metadata(0)
		var entry: Dictionary = meta.get("entry", {})
		if bool(entry.get("eligible", false)):
			item.set_checked(0, true)
			item.set_indeterminate(0, false)
		else:
			item.set_checked(0, false)
			item.set_indeterminate(0, false)
	_update_folder_check_states(_asset_tree.get_root())
	_set_preset_hint("Custom selection (all eligible). Re-select a preset to reset.")
	_update_summary_and_actions()


func _on_deselect_all_pressed() -> void:
	for item in _file_items:
		item.set_checked(0, false)
		item.set_indeterminate(0, false)
	_update_folder_check_states(_asset_tree.get_root())
	_set_preset_hint("Custom selection (none selected). Re-select a preset to reset.")
	_update_summary_and_actions()


func _on_expand_all_pressed() -> void:
	_set_collapsed_recursive(_asset_tree.get_root(), false)


func _on_collapse_all_pressed() -> void:
	_set_collapsed_recursive(_asset_tree.get_root(), true)
	if _asset_tree.get_root():
		_asset_tree.get_root().collapsed = false


func _set_collapsed_recursive(item: TreeItem, collapsed: bool) -> void:
	if item == null:
		return
	item.collapsed = collapsed
	var child := item.get_first_child()
	while child != null:
		_set_collapsed_recursive(child, collapsed)
		child = child.get_next()


func _get_checked_entries() -> Array[Dictionary]:
	var out: Array[Dictionary] = []
	for item in _file_items:
		if item.is_checked(0):
			var meta: Dictionary = item.get_metadata(0)
			var entry: Dictionary = meta.get("entry", {})
			if bool(entry.get("eligible", false)):
				out.append(entry)
	return out


func _update_summary_and_actions() -> void:
	var total := _plan.size()
	var eligible_count := 0
	var selected_count := 0
	var up_to_date_count := 0
	var skip_count := 0

	for entry in _plan:
		var mode: String = entry.get("mode", "skip")
		if bool(entry.get("eligible", false)):
			eligible_count += 1
		elif mode == "up_to_date":
			up_to_date_count += 1
		else:
			skip_count += 1

	for item in _file_items:
		if item.is_checked(0):
			var meta: Dictionary = item.get_metadata(0)
			var entry: Dictionary = meta.get("entry", {})
			if bool(entry.get("eligible", false)):
				selected_count += 1

	_summary_label.text = "Discovered: %d | Eligible: %d | Selected: %d | Up to date: %d | Skipped: %d" % [
		total, eligible_count, selected_count, up_to_date_count, skip_count
	]
	var auto_normal_count := 0
	var rejected_normal_count := 0
	for entry in _plan:
		if bool(entry.get("normal_map_inferred", false)):
			auto_normal_count += 1
		elif bool(entry.get("normal_map_rejected", false)):
			rejected_normal_count += 1
	if auto_normal_count > 0:
		_summary_label.text += " | Auto-detected normals: %d" % auto_normal_count
	if rejected_normal_count > 0:
		_summary_label.text += " | Normal-name review: %d" % rejected_normal_count
	_migrate_button.text = "Migrate Selected (%d)" % selected_count
	_migrate_button.disabled = (_is_busy or selected_count == 0)
	var selected_entries := _get_checked_entries()
	var coverage := CORE.build_coverage_report(
		_plan,
		selected_entries,
		_embedded_container_info,
		CORE.DEFAULT_LOSSLESS_POLICY
	)
	var coverage_summary := _format_coverage_summary(coverage)
	var review := CORE.lossy_review_summary(selected_entries, CORE.DEFAULT_LOSSLESS_POLICY)
	var lossy_total := int(review.get("lossy_lossless_count", 0))
	if lossy_total > 0:
		var lossy_normal := int(review.get("lossy_normal_map_count", 0))
		if lossy_total > lossy_normal:
			coverage_summary += " | Lossy S3TC: review normal maps/gradients/alpha sprites"
		elif lossy_normal > 0:
			coverage_summary += " | Lossy normal-map compression: review normal-map quality"
	_coverage_label.text = coverage_summary
	_update_detail_panel(_asset_tree.get_selected())


func _format_coverage_summary(report: Dictionary) -> String:
	var total_bytes := int(report.get("total_bytes", 0))
	var migrated_bytes := int(report.get("migrated_bytes", 0))
	var embedded: Dictionary = report.get("embedded_containers", {})
	var vram_bytes := int(report.get("projected_vram_delta_bytes", 0))
	var vram_compressed_bytes := int(report.get("projected_vram_compressed_bytes", 0))
	var summary := "Coverage: %d/%d selected (%s / %s) | Skipped: %d" % [
		int(report.get("migrated_count", 0)),
		int(report.get("total_discovered", 0)),
		CORE._format_bytes(migrated_bytes),
		CORE._format_bytes(total_bytes),
		int(report.get("skipped_count", 0)),
	]
	if vram_compressed_bytes != vram_bytes:
		summary += " | Lossless VRAM after migration: %s (%s if compressed)" % [
			CORE._format_bytes(vram_bytes),
			CORE._format_bytes(vram_compressed_bytes),
		]
	var embedded_count := int(embedded.get("count", 0))
	if embedded_count > 0:
		summary += " | Embedded .gltf/.glb: %d" % embedded_count
		if embedded.has("embedded_normal_texture_count"):
			var embedded_normals := int(embedded.get("embedded_normal_texture_count", 0))
			if embedded_normals > 0:
				summary += " (%d normal-map refs)" % embedded_normals
	return summary


func _format_coverage_lines(report: Dictionary) -> Array[String]:
	var lines: Array[String] = []
	var total_bytes := int(report.get("total_bytes", 0))
	var migrated_bytes := int(report.get("migrated_bytes", 0))
	var ratio_pct := float(report.get("migrated_ratio", 0.0)) * 100.0
	lines.append("Coverage: %d/%d textures migrated (%s / %s, %.1f%%)." % [
		int(report.get("migrated_count", 0)),
		int(report.get("total_discovered", 0)),
		CORE._format_bytes(migrated_bytes),
		CORE._format_bytes(total_bytes),
		ratio_pct,
	])
	lines.append("Already DirectStorage: %d (%s). Skipped/unselected: %d (%s)." % [
		int(report.get("already_directstorage_count", 0)),
		CORE._format_bytes(int(report.get("already_directstorage_bytes", 0))),
		int(report.get("skipped_count", 0)),
		CORE._format_bytes(int(report.get("skipped_bytes", 0))),
	])

	var by_reason: Dictionary = report.get("skipped_by_reason", {})
	if not by_reason.is_empty():
		lines.append("Skipped by reason:")
		var reason_keys := by_reason.keys()
		reason_keys.sort()
		for key in reason_keys:
			var bucket: Dictionary = by_reason[key]
			lines.append("  - %s: %d (%s)" % [
				_format_skip_category(str(key)),
				int(bucket.get("count", 0)),
				CORE._format_bytes(int(bucket.get("bytes", 0))),
			])

	var largest: Array = report.get("largest_skipped", [])
	if not largest.is_empty():
		lines.append("Largest skipped/unselected entries:")
		for item in largest:
			if item is Dictionary:
				lines.append("  - %s (%s) [%s]: %s" % [
					str(item.get("source", "")),
					CORE._format_bytes(int(item.get("estimated_bytes", 0))),
					_format_skip_category(str(item.get("reason_category", ""))),
					str(item.get("reason", "")),
				])

	var embedded: Dictionary = report.get("embedded_containers", {})
	var embedded_files: Array = embedded.get("files", [])
	var embedded_count := int(embedded.get("count", embedded_files.size()))
	if embedded_count > 0:
		var embedded_detail := ""
		if embedded.has("embedded_image_count"):
			embedded_detail = " (%d embedded image(s)" % int(embedded.get("embedded_image_count", 0))
			var embedded_normals := int(embedded.get("embedded_normal_texture_count", 0))
			if embedded_normals > 0:
				embedded_detail += ", %d normal-map texture reference(s)" % embedded_normals
			embedded_detail += ")"
		lines.append("Embedded textures in %d .gltf/.glb container(s)%s are not migrated by this tool:" % [embedded_count, embedded_detail])
		var shown := mini(embedded_files.size(), 10)
		for i in shown:
			lines.append("  - %s" % str(embedded_files[i]))
		if embedded_files.size() > shown:
			lines.append("  - ... and %d more" % (embedded_files.size() - shown))

	var vram_delta := int(report.get("projected_vram_delta_bytes", 0))
	var vram_compressed := int(report.get("projected_vram_compressed_bytes", 0))
	if vram_compressed != vram_delta:
		lines.append("Estimated VRAM for migrated lossless textures: %s." % CORE._format_bytes(vram_delta))
		lines.append("If all selected lossless textures use Migrate - VRAM Compressed: about %s." % CORE._format_bytes(vram_compressed))
		lines.append("This is those textures' total GPU memory after migration, not a before/after change.")
	if vram_delta >= 256 * 1024 * 1024:
		var warning := "High VRAM estimate: migrated lossless textures use about %s" % CORE._format_bytes(vram_delta)
		if vram_compressed != vram_delta:
			warning += " (%s if compressed)" % CORE._format_bytes(vram_compressed)
		warning += ". Test a small subset on a 4 GB card or use per-row Migrate - VRAM Compressed / Skip."
		lines.append(warning)
	return lines


func _format_skip_category(category: String) -> String:
	match category:
		"eligible_unselected":
			return "Eligible, not selected"
		"skipped_by_user":
			return "Skipped by user"
		"lossless_skipped_only_lossy":
			return "Lossless kept on .ctex"
		"lossless_too_small":
			return "Lossless too small"
		"lossless_ui_excluded":
			return "Lossless in UI/icon path"
		"promoted_lossless_uncompressed":
			return "Lossless to VRAM Uncompressed"
		"promoted_lossless_compressed":
			return "Lossless to VRAM Compressed"
		"missing_sidecar":
			return "Missing .import file"
		"unreadable_sidecar":
			return "Unreadable .import file"
		"unsupported_codec":
			return "Unsupported compression mode"
		"dds_incompatible":
			return "Unsupported DDS"
		"unsupported_source":
			return "Unsupported source"
		"unknown":
			return "Unknown"
		_:
			return category.replace("_", " ").capitalize()


func _format_lossy_migration_warning(review: Dictionary) -> String:
	var count := int(review.get("lossy_lossless_count", 0))
	var bytes := int(review.get("lossy_lossless_bytes", 0))
	var savings := int(review.get("estimated_vram_savings_bytes", 0))
	var normal_count := int(review.get("possible_normal_map_count", 0))
	var normal_bytes := int(review.get("possible_normal_map_bytes", 0))
	var auto_normal_count := int(review.get("auto_normal_map_count", 0))
	var auto_normal_bytes := int(review.get("auto_normal_map_bytes", 0))
	var lossy_normal_count := int(review.get("lossy_normal_map_count", 0))
	var lossy_normal_bytes := int(review.get("lossy_normal_map_bytes", 0))
	var generic_lossy_count := maxi(0, count - lossy_normal_count)
	var text := "About to migrate %d Lossless texture(s) (%s) to lossy VRAM Compressed.\n\n" % [
		count, CORE._format_bytes(bytes)
	]
	text += "Estimated VRAM saving vs VRAM Uncompressed: about %s (estimate).\n" % CORE._format_bytes(savings)
	if normal_count > 0:
		text += "Possible normal maps (filename suggests a normal map) still on Detect/generic BC1: %d (%s). Consider Action > Migrate - Normal Map (BC5), Migrate - VRAM Uncompressed, or Skip.\n" % [
			normal_count, CORE._format_bytes(normal_bytes)
		]
	elif auto_normal_count > 0:
		text += "Auto-detected normal maps in this selection: %d (%s); these use the Normal Map (BC5, linear) path, not generic BC1.\n" % [
			auto_normal_count, CORE._format_bytes(auto_normal_bytes)
		]
	elif lossy_normal_count > 0:
		text += "Normal-map compression in this selection: %d (%s). These use BC5/BC7 normal-map compression, not S3TC BC1/BC3.\n" % [
			lossy_normal_count, CORE._format_bytes(lossy_normal_bytes)
		]
	else:
		text += "No unconfirmed filename-identified normal-map risks were found; still review normal maps manually.\n"
	if generic_lossy_count == 0 and lossy_normal_count > 0:
		text += "\nBC5/BC7 normal-map compression is lossy; verify normal-map quality before migrating.\n\nContinue with lossy migration?"
	elif generic_lossy_count > 0 and lossy_normal_count > 0:
		text += "\nGeneric lossy VRAM Compressed textures use S3TC BC1/BC3, which can visibly degrade smooth gradients, fine grain, and alpha sprites. Normal-map rows use BC5/BC7.\n\nContinue with lossy migration?"
	else:
		text += "\nS3TC BC1/BC3 is lossy. Normal maps, smooth gradients, fine grain, and alpha sprites may show visible degradation.\n\nContinue with lossy migration?"
	return text


# ==============================================================================
# Migration Execution & Reimport
# ==============================================================================

func _log(msg: String) -> void:
	_log_label.visible = true
	_log_label.append_text(msg + "\n")
	if msg.begins_with("[ERROR]"):
		push_error("[DirectStorage Migration] " + msg)
	elif msg.begins_with("[WARN]"):
		push_warning("[DirectStorage Migration] " + msg)


func _set_busy(busy: bool) -> void:
	_is_busy = busy
	_scan_button.disabled = busy
	_restore_button.disabled = busy
	_migrate_button.disabled = busy or (_get_checked_entries().is_empty())
	_progress_bar.visible = busy


func _get_auto_detected_normal_entries(entries: Array) -> Array[Dictionary]:
	var out: Array[Dictionary] = []
	for entry in entries:
		if entry is Dictionary and bool((entry as Dictionary).get("normal_map_inferred", false)):
			out.append(entry as Dictionary)
	return out


func _build_auto_normal_confirmation_text(entries: Array) -> String:
	var names: Array[String] = []
	for entry in entries:
		if entry is Dictionary:
			names.append(str((entry as Dictionary).get("source", "")).get_file())
	var shown: Array = names.slice(0, min(names.size(), AUTO_NORMAL_CONFIRM_MAX_NAMES))
	var lines: PackedStringArray = PackedStringArray([
		"%d selected texture(s) were auto-detected as normal maps." % entries.size(),
		"Please verify they are really normal maps and not regular assets (for example a UI or idle texture whose name contains \"_normal\").",
		"",
	])
	for line in shown:
		lines.append("  - " + line)
	if names.size() > shown.size():
		lines.append("  ... and %d more (use the Auto-Detected Normal Maps Only filter to review all)" % (names.size() - shown.size()))
	lines.append("")
	lines.append("Continue migrating these as normal maps (BC5 / RGTC_RG)?")
	return "\n".join(lines)


func _prepare_auto_normal_confirmation(entries: Array) -> bool:
	var auto_normals := _get_auto_detected_normal_entries(entries)
	if auto_normals.is_empty():
		return false
	_pending_action = CONFIRM_AUTO_NORMAL
	_confirm_dialog.ok_button_text = "Migrate Anyway"
	_confirm_dialog.cancel_button_text = "Cancel"
	_confirm_dialog.dialog_text = _build_auto_normal_confirmation_text(auto_normals)
	return true


func _on_migrate_pressed(auto_normal_confirmed: bool = false) -> void:
	if _is_busy:
		return
	var selected := _get_checked_entries()
	if selected.is_empty():
		return

	var fs := EditorInterface.get_resource_filesystem()
	if fs != null and fs.is_scanning():
		_log("[WARN] Cannot start migration: EditorFileSystem is currently scanning. Please wait and retry.")
		return

	if not auto_normal_confirmed and _prepare_auto_normal_confirmation(selected):
		_confirm_dialog.popup_centered()
		return

	var review := CORE.lossy_review_summary(selected, CORE.DEFAULT_LOSSLESS_POLICY)
	if int(review.get("lossy_lossless_count", 0)) > 0:
		_pending_action = CONFIRM_LOSSY_MIGRATE
		_pending_migration_entries = selected
		_confirm_dialog.ok_button_text = "Migrate Lossy"
		_confirm_dialog.cancel_button_text = "Cancel"
		_confirm_dialog.dialog_text = _format_lossy_migration_warning(review)
		_confirm_dialog.popup_centered()
		return

	_start_migration(selected)


func _start_migration(selected: Array[Dictionary]) -> void:
	if _is_busy or selected.is_empty():
		return
	var fs := EditorInterface.get_resource_filesystem()
	if fs != null and fs.is_scanning():
		_log("[WARN] Cannot start migration: EditorFileSystem is currently scanning. Please wait and retry.")
		return

	_set_busy(true)
	_progress_bar.value = 5.0

	_log("--- Starting Migration of %d Textures ---" % selected.size())

	# 1. Create ZIP backup
	_log("Step 1/5: Packing original .import files into ZIP archive...")
	var backup_res: Dictionary = CORE.create_zip_backup(selected)
	if not bool(backup_res.get("ok", false)):
		_log("[ERROR] Backup failed: %s" % backup_res.get("error", "Unknown error"))
		_set_busy(false)
		return

	_log("ZIP backup created: %s" % backup_res.get("zip_res_path", ""))
	_progress_bar.value = 25.0
	await get_tree().process_frame

	# 2. Mutate .import files
	_log("Step 2/5: Rewriting .import sidecars (preserving exact UIDs)...")
	var apply_res: Dictionary = CORE.apply_migration(selected, _plan, CORE.DEFAULT_LOSSLESS_POLICY)
	var to_reimport: Array[String] = apply_res.get("reimport_sources", [])
	if apply_res.has("coverage"):
		for coverage_line in _format_coverage_lines(apply_res.get("coverage", {})):
			_log(coverage_line)
	if not bool(apply_res.get("ok", false)):
		for f in apply_res.get("failed", []):
			_log("[WARN] %s: %s" % [f.get("source", "").get_file(), f.get("error", "")])

	_progress_bar.value = 40.0
	await get_tree().process_frame

	# 3. Uncache live CompressedTexture2D instances before reimport to prevent "Bad header" errors
	for src in to_reimport:
		if ResourceLoader.has_cached(src):
			var cached := ResourceLoader.load(src, "", ResourceLoader.CACHE_MODE_REUSE)
			if cached != null and cached is CompressedTexture2D:
				cached.take_over_path("")

	# 4. Batch reimport
	_log("Step 3/5: Reimporting %d textures via EditorFileSystem..." % to_reimport.size())
	if fs != null and not to_reimport.is_empty():
		var total := to_reimport.size()
		var processed := 0
		var current_batch := PackedStringArray()

		for src in to_reimport:
			current_batch.append(src)
			if current_batch.size() >= BATCH_SIZE:
				fs.reimport_files(current_batch)
				current_batch.clear()
				processed += BATCH_SIZE
				_progress_bar.value = 40.0 + (float(processed) / float(total)) * 30.0
				await get_tree().process_frame

		if not current_batch.is_empty():
			fs.reimport_files(current_batch)
			current_batch.clear()
			_progress_bar.value = 70.0
			await get_tree().process_frame

	# 5. Verify post-reimport state
	_log("Step 4/5: Verifying migration results and artifacts...")
	var verify_results := CORE.verify_migration(selected)
	var verified_entries: Array = []
	for v in verify_results:
		if bool(v.get("verified", false)):
			verified_entries.append(v)
		else:
			_log("[WARN] Verification failure on %s: %s" % [v.get("source", "").get_file(), v.get("detail", "")])

	_log("Verification complete: %d/%d successfully verified." % [verified_entries.size(), selected.size()])
	_progress_bar.value = 85.0
	await get_tree().process_frame

	# 6. Cleanup replaced artifacts (verified entries only; live artifacts are preserved)
	if _auto_delete_check.button_pressed and not verified_entries.is_empty():
		var to_clean := CORE.filter_verified_entries(selected, verify_results)
		_log("Step 5/5: Deleting replaced texture cache artifacts from .godot/imported/...")
		var del_results := CORE.cleanup_old_artifacts(to_clean)
		var total_deleted := 0
		for d in del_results:
			total_deleted += d.get("deleted", []).size()
		var reverted_del := CORE.cleanup_reverted_artifacts(to_clean)
		for d in reverted_del:
			total_deleted += d.get("deleted", []).size()
		_log("Cleaned up %d obsolete cache files." % total_deleted)

	var failed_count := selected.size() - verified_entries.size()
	_progress_bar.value = 100.0
	if failed_count == 0:
		_log("--- Migration Completed Successfully! ---")
	else:
		_log("[WARN] Migration finished with %d verification failure(s) (%d/%d verified)." % [
			failed_count, verified_entries.size(), selected.size()
		])
	_set_busy(false)

	# Rescan to reflect updated state in the tree
	_on_scan_pressed()


# ==============================================================================
# Rollback / Restore
# ==============================================================================

func _on_restore_pressed() -> void:
	var backups := CORE.get_available_backups()
	if backups.is_empty():
		_log("No previous migration ZIP backups found in %s" % CORE.DEFAULT_BACKUP_DIR)
		_restore_file_dialog.current_dir = ProjectSettings.globalize_path(CORE.DEFAULT_BACKUP_DIR)
		_restore_file_dialog.popup_centered()
		return

	# Default to latest backup
	_pending_restore_zip = backups[0]
	_pending_action = CONFIRM_RESTORE
	_confirm_dialog.ok_button_text = "OK"
	_confirm_dialog.cancel_button_text = "Cancel"
	_confirm_dialog.dialog_text = "Restore original .import files and remove generated .dstex textures from latest backup?\n\nBackup file:\n%s" % _pending_restore_zip
	_confirm_dialog.popup_centered()


func _on_restore_file_selected(path: String) -> void:
	_pending_restore_zip = path
	_pending_action = CONFIRM_RESTORE
	_confirm_dialog.ok_button_text = "OK"
	_confirm_dialog.cancel_button_text = "Cancel"
	_confirm_dialog.dialog_text = "Restore original .import files and remove generated .dstex textures from:\n\n%s" % _pending_restore_zip
	_confirm_dialog.popup_centered()


func _on_confirm_dialog_confirmed() -> void:
	if _pending_action == CONFIRM_AUTO_NORMAL:
		_pending_action = ""
		_confirm_dialog.ok_button_text = "OK"
		_confirm_dialog.cancel_button_text = "Cancel"
		_on_migrate_pressed(true)
		return
	if _pending_action == CONFIRM_RESTART:
		_pending_action = ""
		_confirm_dialog.ok_button_text = "OK"
		_log("Asking the editor to reload the project (confirm its own prompt if it appears)...")
		# This tool is an exclusive window: an editor confirmation popped while it
		# is still visible can end up unreachable behind it (that is why the editor
		# appeared not to restart). Hide first, then ask on the next idle frame.
		hide()
		_request_editor_restart.call_deferred()
		return
	if _pending_action == CONFIRM_LOSSY_MIGRATE:
		_pending_action = ""
		_confirm_dialog.ok_button_text = "OK"
		var pending: Array[Dictionary] = _pending_migration_entries
		_pending_migration_entries = []
		_start_migration(pending)
		return
	_begin_restore()


## Runs after this window is hidden. EditorInterface.restart_editor() can ask its
## own questions (unsaved resources, a playing project, an untitled scene), and all
## of those need a reachable editor dialog rather than a modal tool window.
##
## It also waits for the editor's own filesystem work to settle first: a scan or
## import still running while the editor tears down is what crashed the previous
## attempt inside ProgressDialog::add_task (the editor then closed without
## relaunching, because a crashed process never reaches the restart-on-exit
## hand-off).
func _request_editor_restart() -> void:
	if not is_inside_tree():
		return

	var fs := EditorInterface.get_resource_filesystem()
	if fs != null:
		var deadline_msec := Time.get_ticks_msec() + RESTART_SETTLE_TIMEOUT_MS
		while (fs.is_scanning() or fs.is_importing()) and Time.get_ticks_msec() < deadline_msec:
			if not is_inside_tree():
				return
			await get_tree().process_frame

	if not is_inside_tree():
		return
	EditorInterface.restart_editor(true)


## Commits the restore on disk and then asks for the editor restart that makes
## Godot reimport the restored sidecars.
##
## The tool deliberately does not call EditorFileSystem.reimport_files()/scan()
## any more. EditorFileSystem::_update_scan_actions() -> reimport_files() ->
## EditorProgress -> EditorNode::progress_add_task() -> ProgressDialog::add_task()
## runs against the editor's progress dialog, and the engine frees that dialog in
## EditorNode::NOTIFICATION_EXIT_TREE while EditorNode::singleton (and the member
## pointer) is still set, so a scan/import that is still settling when the editor
## is closed dereferences a freed ProgressDialog (measured: 0xc0000005 inside
## ProgressDialog::add_task, both before and after the earlier deferred-scan
## change). A restart is the editor's own, well-tested path for "import files
## changed on disk": the startup scan reimports them before anything else runs.
func _begin_restore() -> void:
	if _pending_restore_zip.is_empty():
		return
	if _is_busy:
		# A second confirmation while the restore is still running would start a
		# concurrent restore over the same sidecars.
		return

	var fs := EditorInterface.get_resource_filesystem()
	if fs != null and (fs.is_scanning() or fs.is_importing()):
		_log("[WARN] Cannot start restore: the editor is still scanning or importing. Please wait and retry.")
		return

	_set_busy(true)
	_log("--- Restoring from ZIP: %s ---" % _pending_restore_zip)

	var res := CORE.restore_from_zip(_pending_restore_zip)
	if not bool(res.get("ok", false)):
		_log("[ERROR] Restore failed: %s" % res.get("error", "Unknown error"))
		_set_busy(false)
		return

	var restored: Array[String] = res.get("reimport_sources", [])
	_pending_restore_zip = ""
	_restored_sources = restored
	_progress_bar.value = 100.0
	_log("Restored %d .import file(s) and removed the migrated artifacts." % restored.size())
	_set_busy(false)
	_on_scan_pressed()
	_prompt_restart(restored.size())


## Offers the restart. Declining leaves the sidecars restored on disk; the next
## editor start still reimports them, so the restore is already committed.
func _prompt_restart(restored_count: int) -> void:
	_pending_action = CONFIRM_RESTART
	_confirm_dialog.ok_button_text = "OK"
	_confirm_dialog.dialog_text = (
		"Restored %d .import file(s).\n\n"
		+ "The editor must restart so Godot reimports the restored textures; the startup scan does this automatically. "
		+ "Unsaved scene changes are saved first.\n\nRestart the editor now?\n\n"
		+ "(The restore is already saved to disk. If the editor does not come back, open the project again; "
		+ "you can also use Project > Reload Current Project. Choosing '" + RESTART_CANCEL_TEXT
		+ "' reimports them here instead.)"
	) % restored_count
	_confirm_dialog.cancel_button_text = RESTART_CANCEL_TEXT
	_confirm_dialog.popup_centered()


## Cancel of the restart prompt (AcceptDialog also emits this for the title-bar X).
## The sidecars are restored but the .ctex artifacts were removed by the migration,
## so the project is unusable (e.g. running the game fails on every missing texture)
## until a reimport. Cancelling therefore reimports in this session.
func _on_confirm_dialog_canceled() -> void:
	if _pending_action == CONFIRM_LOSSY_MIGRATE:
		_pending_action = ""
		_pending_migration_entries = []
		_confirm_dialog.ok_button_text = "OK"
		_confirm_dialog.cancel_button_text = "Cancel"
		return
	if _pending_action == CONFIRM_AUTO_NORMAL:
		_pending_action = ""
		_confirm_dialog.ok_button_text = "OK"
		_confirm_dialog.cancel_button_text = "Cancel"
		return
	if _pending_action != CONFIRM_RESTART:
		_pending_action = CONFIRM_RESTORE
		_confirm_dialog.cancel_button_text = "Cancel"
		return
	_pending_action = ""
	_confirm_dialog.cancel_button_text = "Cancel"
	_reimport_after_skipped_restart.call_deferred()


## Imports exactly the restored sources, the way the migration tool already does.
## Deferred so the editor is not re-entered from inside the dialog's own signal.
## Running the game before this finishes loads .ctex files that do not exist yet.
func _reimport_after_skipped_restart() -> void:
	if not is_inside_tree():
		return

	var fs := EditorInterface.get_resource_filesystem()
	if fs == null or _restored_sources.is_empty():
		_log("[WARN] Restart skipped. The restored textures are not reimported; restart the editor before running the game.")
		return

	var paths := PackedStringArray(_restored_sources)
	_restored_sources = []
	_set_busy(true)
	_progress_bar.value = 10.0
	_log("Restart skipped. Reimporting %d restored texture(s) now; do not run the game until this finishes..." % paths.size())

	fs.reimport_files(paths)

	var deadline_msec := Time.get_ticks_msec() + RESTART_SETTLE_TIMEOUT_MS
	while fs.is_scanning() or fs.is_importing():
		if not is_inside_tree():
			return
		if Time.get_ticks_msec() > deadline_msec:
			_log("[WARN] The editor is still importing. Wait for its progress dialog to finish before running the game.")
			_set_busy(false)
			return
		_progress_bar.value = minf(95.0, _progress_bar.value + 1.5)
		await get_tree().process_frame

	if not is_inside_tree():
		return
	_progress_bar.value = 100.0
	_set_busy(false)
	_log("Reimport finished. The restored textures are available; running the game is safe now.")
	_on_scan_pressed()
